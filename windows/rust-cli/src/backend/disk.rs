use std::sync::Arc;

use backend_rust::DEFAULT_SECTOR_SIZE;
use backend_rust::DiskParams;
use backend_rust::Media;
use backend_rust::RemovePolicy;
use network_core::AuthCredentials;
use network_core::LogicalSessionId;
use network_core::NetworkSessionRequest;
use network_core::ReconnectPolicy;
use network_core::ServerUrl;

use crate::NetworkMedia;

use super::CliHost;
use super::TracingMedia;
use super::media::dense_memory_media;
use super::media::mib_to_bytes;
use super::media::sparse_memory_media;
use super::mount::MountedNetworkDisk;
use super::types::AppResult;
use super::types::CreateLocalDiskRequest;
use super::types::CreateLocalDiskSource;
use super::types::NetworkMountResult;
use super::types::RemoveDeviceSelector;
use super::types::RemoveDiskReport;

impl CliHost {
    pub fn create_local_disk(&self, request: CreateLocalDiskRequest) -> AppResult<u32> {
        let CreateLocalDiskRequest {
            source,
            read_only,
            page_delivery,
            sparse,
            queue_depth,
            read_worker_count,
            device_id,
        } = request;

        let (media, source_read_only) = match source {
            CreateLocalDiskSource::SizeMib(size_mib) => {
                let size_bytes = mib_to_bytes(size_mib)?;
                let media = if sparse {
                    sparse_memory_media(size_bytes)
                } else {
                    dense_memory_media(size_bytes, page_delivery)?
                };
                (media, false)
            }
            CreateLocalDiskSource::FilePath(file_path) => {
                let opened = self
                    .img_host
                    .open_existing(
                        std::path::Path::new(&file_path),
                        read_only,
                        DEFAULT_SECTOR_SIZE,
                    )
                    .map_err(|error| error.to_string())?;
                let source_read_only = opened.read_only;
                (opened.media, source_read_only)
            }
        };
        let defaults = DiskParams::default();
        let params = DiskParams {
            device_id,
            queue_depth: queue_depth.unwrap_or(defaults.queue_depth),
            read_worker_count: read_worker_count.unwrap_or(defaults.read_worker_count),
            read_only: read_only || source_read_only,
            ..defaults
        };

        let _change = self.disk_changes.lock().expect("disk changes");
        self.context
            .create_disk(params, media)
            .map_err(|failure| failure.code)
    }

    pub fn mount_network_disk(
        &self,
        server_url: &str,
        claim_code: &str,
        device_id: Option<u32>,
        cache_enabled: bool,
        reconnect_enabled: bool,
        allow_read_only_cache: bool,
    ) -> AppResult<NetworkMountResult> {
        let server_url = ServerUrl::parse(server_url).map_err(|error| error.to_string())?;
        let device_id = match device_id {
            Some(device_id) => device_id,
            None => self
                .context
                .first_free_device_id()
                .ok_or_else(|| "no-free-devid".to_string())?,
        };

        if self.network_mounts.mounted(device_id).is_some() {
            return Err("devid-already-exists".into());
        }
        let credentials =
            AuthCredentials::from_claim_code(claim_code).map_err(|error| error.to_string())?;
        /* 压缩默认关闭；只在 `compact devid=<id> <true|false>` 中按盘开启。 */
        let compact = Arc::new(compact::CompactSession::new(cache_enabled, false));
        let request = NetworkSessionRequest {
            logical_session_id: LogicalSessionId::new(u64::from(device_id)),
            server_url: server_url.clone(),
            credentials,
            reconnect: if reconnect_enabled {
                ReconnectPolicy::Auto
            } else {
                ReconnectPolicy::Disabled
            },
            codec: Arc::new(host_media::CompactCodec::new(Arc::clone(&compact))),
        };
        let session = self
            .network_mounts
            .open_session(request)
            .map_err(|error| error.to_string())?;
        let result = (|| {
            let metadata = session.metadata();
            let disk_id = session.remote_disk_id().to_owned();
            let cache_defaults = self.network_cache_defaults();
            let media = NetworkMedia::bind_with_cache_policy(
                disk_id.clone(),
                session.clone(),
                metadata,
                false,
                cache_enabled,
                cache_defaults,
                allow_read_only_cache,
            )
            .map_err(|error| error.to_string())?;

            let mounted = MountedNetworkDisk::new(
                server_url.to_string(),
                session.clone(),
                compact,
                media.cache_enabled(),
                reconnect_enabled,
            );

            let media = media.with_invalidation_handler(mounted.cleanup_marker());
            let params = DiskParams {
                device_id: Some(device_id),
                read_only: metadata.read_only,
                ..DiskParams::default()
            };

            /* 只给网络盘套一层抓包装饰器：记录的是 AppKernel 交给介质的系统读
            写请求，cache 内部的 LoadRemote、RMW 和回写不在这里出现，之后用
            网络抓包对比。 */
            let cached = media.cache_enabled();
            let media: Arc<dyn Media> = Arc::new(TracingMedia::new(
                media,
                Arc::clone(&self.disk_capture),
                device_id,
                cached,
            ));
            let _change = self.disk_changes.lock().expect("disk changes");
            self.network_mounts.ensure_unique_mount(
                server_url.as_str(),
                &disk_id,
                metadata.backend_id,
            )?;
            self.context
                .create_disk(params, media)
                .map_err(|failure| failure.code)?;
            let result = mounted.mount_result(device_id);
            self.network_mounts.insert(device_id, mounted);
            Ok(result)
        })();
        if result.is_err() {
            let _ = session.close();
            self.network_mounts.forget_failed_mount(device_id);
        }
        result
    }

    pub fn remove_disk(&self, device_id: u32) -> AppResult<()> {
        let _change = self.disk_changes.lock().expect("disk changes");
        self.detach_disk(device_id)
    }

    fn detach_disk(&self, device_id: u32) -> AppResult<()> {
        if let Some(mounted) = self.network_mounts.mounted(device_id) {
            mounted.shutdown();
        }
        // remove 失败时后端仍可持盘。保留登记、待处理通知及仍可用的会话。
        let media = self.context.remove_disk(device_id, RemovePolicy::Discard)?;
        drop(media);
        if let Some(mounted) = self.network_mounts.take(device_id) {
            let _ = mounted.session.close();
        }
        Ok(())
    }

    /// 删除一个或多个盘。`devid=all` 先固定待处理列表，再逐盘尝试；
    /// 某块失败不阻断后续盘。单盘与批量都返回同一种逐盘结果。
    pub fn remove_devices(&self, selector: RemoveDeviceSelector) -> Vec<RemoveDiskReport> {
        let device_ids = match selector {
            RemoveDeviceSelector::All => self
                .context
                .snapshot_disks()
                .into_iter()
                .map(|disk| disk.device_id)
                .collect::<Vec<_>>(),
            RemoveDeviceSelector::One(device_id) => vec![device_id],
        };

        remove_device_sequence(device_ids, |device_id| self.remove_disk(device_id))
    }

    pub fn reap_dead_network_disks(&self) -> Vec<u32> {
        let _change = self.disk_changes.lock().expect("disk changes");
        let mut removed = Vec::new();
        for id in self.network_mounts.cleanup_device_ids() {
            if let Err(error) = self.detach_disk(id) {
                eprintln!("auto-remove-dead-network-disk devid={id}: {error}");
            } else {
                removed.push(id);
            }
        }
        removed
    }
}

pub(crate) fn remove_device_sequence<F>(
    device_ids: Vec<u32>,
    mut remove: F,
) -> Vec<RemoveDiskReport>
where
    F: FnMut(u32) -> AppResult<()>,
{
    let mut reports = Vec::with_capacity(device_ids.len());
    for device_id in device_ids {
        let error = remove(device_id).err();
        reports.push(RemoveDiskReport { device_id, error });
    }
    reports
}
