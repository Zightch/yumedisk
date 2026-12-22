use std::sync::Arc;

use backend_rust::DiskParams;
use backend_rust::Media;
use backend_rust::RemovePolicy;
use network_core::client::compact_versions_for_cache;
use network_core::client::AuthCredentials;
use network_core::client::LogicalSessionId;
use network_core::client::NetworkSessionRequest;
use network_core::client::ReconnectPolicy;
use network_core::config::NetworkRuntimeConfigHandle;
use network_core::config::ServerUrl;

use crate::NetworkMedia;

use super::media::mib_to_bytes;
use super::media::open_raw_file_media;
use super::mount::close_session_for_cleanup;
use super::mount::MountedNetworkDisk;
use super::types::AppResult;
use super::types::CreateLocalDiskRequest;
use super::types::CreateLocalDiskSource;
use super::types::NetworkMountResult;
use super::types::RemoveDeviceSelector;
use super::CliHost;
use super::TracingMedia;

impl CliHost {
    pub fn create_local_disk(&mut self, request: CreateLocalDiskRequest) -> AppResult<u32> {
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
                let media: Arc<dyn Media> = if sparse {
                    Arc::new(host_media::SparseMemoryMedia::new(size_bytes))
                } else {
                    Arc::new(
                        host_media::DenseMemoryMedia::with_page_delivery(
                            size_bytes,
                            page_delivery,
                        )
                        .map_err(|error| error.to_string())?,
                    )
                };
                (media, false)
            }
            CreateLocalDiskSource::FilePath(file_path) => {
                let media = open_raw_file_media(&file_path, read_only)?;
                let source_read_only = media.read_only();
                (Arc::new(media) as Arc<dyn Media>, source_read_only)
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

        let Some(session) = self.context.current() else {
            return Err("session-not-open".to_string());
        };
        match session.create_disk(params, media) {
            Ok(disk) => Ok(disk.device_id()),
            Err(error) => Err(super::create_error_code(&error.kind)),
        }
    }

    pub fn mount_network_disk(
        &mut self,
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

        let credentials =
            AuthCredentials::from_claim_code(claim_code).map_err(|error| error.to_string())?;
        let request = NetworkSessionRequest {
            logical_session_id: LogicalSessionId::new(u64::from(device_id)),
            server_url: server_url.clone(),
            credentials,
            reconnect: if reconnect_enabled {
                ReconnectPolicy::Auto
            } else {
                ReconnectPolicy::Disabled
            },
            runtime_config: NetworkRuntimeConfigHandle::new(self.network_runtime_config),
            compact_versions: compact_versions_for_cache(cache_enabled),
        };
        let opened = self
            .network_mounts
            .open_session(request)
            .map_err(|error| error.to_string())?;
        let metadata = opened.metadata;
        let session = opened.session.clone();
        let disk_id = opened.disk_id.clone();
        let connection = session
            .active_connection()
            .ok_or_else(|| "network session has no active connection".to_string())?;
        self.network_mounts
            .ensure_unique_mount(server_url.as_str(), &disk_id, metadata.backend_id)
            .map_err(|error| {
                if close_session_for_cleanup(&session) {
                    self.network_mounts
                        .release_connection_after_session_close(&connection);
                }
                self.network_mounts.unregister_matrix_session(device_id);
                error
            })?;

        let cache_defaults = self.network_cache_defaults;
        let media = NetworkMedia::bind_with_cache_policy(
            disk_id.clone(),
            session.clone(),
            metadata,
            false,
            cache_enabled,
            cache_defaults,
            allow_read_only_cache,
        )
        .map_err(|error| {
            if close_session_for_cleanup(&session) {
                self.network_mounts
                    .release_connection_after_session_close(&connection);
            }
            self.network_mounts.unregister_matrix_session(device_id);
            error.to_string()
        })?
        .with_invalidation_handler(self.network_mounts.cleanup_marker(device_id));

        let mounted = MountedNetworkDisk::new(
            server_url.to_string(),
            disk_id,
            metadata.backend_id,
            session.clone(),
            metadata.disk_size_bytes,
            metadata.read_only,
            media.cache_enabled(),
            reconnect_enabled,
        );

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
        let Some(backend_session) = self.context.current() else {
            self.network_mounts.clear_cleanup_mark(device_id);
            if close_session_for_cleanup(&session) {
                self.network_mounts
                    .release_connection_after_session_close(&connection);
            }
            self.network_mounts.unregister_matrix_session(device_id);
            return Err("session-not-open".to_string());
        };
        if let Err(error) = backend_session.create_disk(params, media) {
            self.network_mounts.clear_cleanup_mark(device_id);
            if close_session_for_cleanup(&session) {
                self.network_mounts
                    .release_connection_after_session_close(&connection);
            }
            self.network_mounts.unregister_matrix_session(device_id);
            return Err(super::create_error_code(&error.kind));
        }

        self.network_mounts.insert(device_id, mounted.clone());

        Ok(mounted.mount_result(device_id))
    }

    pub fn remove_disk(&mut self, device_id: u32) -> AppResult<()> {
        // Stop network callbacks before asking AppKernel to join disk workers.
        // The workers can be inside Media::read_bytes/stage_write, so waiting
        // for AkRemoveDisk first would make a disconnected session stall exit.
        // 应用侧删除/拔出与 tauri 同口径：非安全删除，按 Discard 收口。
        let mounted = self.network_mounts.take(device_id);
        if let Some(mounted) = &mounted {
            mounted.shutdown();
        }

        match self.context.remove_disk(device_id, RemovePolicy::Discard) {
            Ok(Some(media)) => drop(media),
            /* 目标已经不存在（例如系统先一步拆掉）也是删除成功。 */
            Ok(None) => {}
            Err(code) => {
                if let Some(mounted) = mounted {
                    let active_connection = mounted
                        .session
                        .active_connection()
                        .unwrap_or_else(|| Arc::clone(mounted.session.connection()));
                    self.network_mounts
                        .release_connection_after_session_close(&active_connection);
                    self.network_mounts.unregister_matrix_session(device_id);
                }
                return Err(code);
            }
        }

        if let Some(mounted) = mounted {
            let active_connection = mounted
                .session
                .active_connection()
                .unwrap_or_else(|| Arc::clone(mounted.session.connection()));
            let session_closed = close_session_for_cleanup(&mounted.session);
            if session_closed {
                self.network_mounts
                    .release_connection_after_session_close(&active_connection);
            }
        }
        self.network_mounts.unregister_matrix_session(device_id);
        self.network_mounts.clear_cleanup_mark(device_id);
        self.disabled_devices.remove(&device_id);

        Ok(())
    }

    pub fn remove_devices(&mut self, selector: RemoveDeviceSelector) -> AppResult<Vec<u32>> {
        let device_ids = match selector {
            RemoveDeviceSelector::All => self
                .context
                .snapshot_disks()
                .into_iter()
                .map(|disk| disk.device_id)
                .collect::<Vec<_>>(),
            RemoveDeviceSelector::One(device_id) => vec![device_id],
        };

        for device_id in &device_ids {
            self.remove_disk(*device_id)?;
        }
        Ok(device_ids)
    }

    pub(super) fn remove_all_disks_for_shutdown(&mut self) {
        let device_ids = self
            .context
            .snapshot_disks()
            .into_iter()
            .map(|disk| disk.device_id)
            .collect::<Vec<_>>();

        for device_id in device_ids {
            if let Ok(media) = self.context.remove_disk(device_id, RemovePolicy::Discard) {
                drop(media);
            }
            let _ = self.network_mounts.take(device_id);
            self.network_mounts.clear_cleanup_mark(device_id);
        }
    }

    pub fn reap_dead_network_disks(&mut self) -> AppResult<Vec<u32>> {
        let removals = self.network_mounts.cleanup_device_ids();

        let mut removed = Vec::new();
        for device_id in &removals {
            self.remove_disk(*device_id)?;
            removed.push(*device_id);
        }
        for device_id in removals {
            self.network_mounts.clear_cleanup_mark(device_id);
        }
        Ok(removed)
    }
}
