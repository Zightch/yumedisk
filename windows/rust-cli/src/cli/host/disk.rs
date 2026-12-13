use std::sync::Arc;

use backend_rust::DiskConfig;
use backend_rust::Media;
use backend_rust::YUMEDISK_MAX_TARGETS;
use backend_rust::YUMEDISK_MAX_USABLE_TARGET_ID;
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
use super::types::RemoveTargetSelector;
use super::CliHost;
use super::TracingMedia;

impl CliHost {
    pub fn create_local_disk(&mut self, request: CreateLocalDiskRequest) -> AppResult<u32> {
        let CreateLocalDiskRequest {
            source,
            read_only,
            page_delivery,
            sparse,
            read_split_bytes,
            queue_depth,
            read_worker_count,
            target_id,
        } = request;
        let target_id = target_id.unwrap_or_else(|| self.context.find_first_free_target());
        if target_id >= YUMEDISK_MAX_TARGETS {
            return Err("no-free-target".to_string());
        }

        let (media, disk_size_bytes, source_read_only) = match source {
            CreateLocalDiskSource::SizeMib(size_mib) => {
                let size_bytes = mib_to_bytes(size_mib)?;
                let media: Box<dyn Media> = if sparse {
                    Box::new(host_media::SparseMemoryMedia::new(size_bytes))
                } else {
                    Box::new(
                        host_media::DenseMemoryMedia::with_page_delivery(
                            size_bytes,
                            page_delivery,
                        )
                        .map_err(|error| error.to_string())?,
                    )
                };
                (media, size_bytes, false)
            }
            CreateLocalDiskSource::FilePath(file_path) => {
                let media = open_raw_file_media(&file_path, read_only)?;
                let size_bytes = media.size_bytes();
                let source_read_only = media.read_only();
                (
                    Box::new(media) as Box<dyn Media>,
                    size_bytes,
                    source_read_only,
                )
            }
        };
        let defaults = DiskConfig::default();
        let disk_config = DiskConfig {
            target_id,
            disk_size_bytes,
            queue_depth: queue_depth.unwrap_or(defaults.queue_depth),
            read_worker_count: read_worker_count.unwrap_or(defaults.read_worker_count),
            read_only: read_only || source_read_only,
            read_split_bytes,
            ..defaults
        };

        let mut error_text = String::new();
        if !self
            .context
            .create_managed_disk(disk_config, media, Some(&mut error_text))
        {
            if error_text.is_empty() {
                error_text = "create-failed".to_string();
            }
            return Err(error_text);
        }

        Ok(target_id)
    }

    pub fn mount_network_disk(
        &mut self,
        server_url: &str,
        claim_code: &str,
        target_id: Option<u32>,
        cache_enabled: bool,
        reconnect_enabled: bool,
        allow_read_only_cache: bool,
    ) -> AppResult<NetworkMountResult> {
        let server_url = ServerUrl::parse(server_url).map_err(|error| error.to_string())?;
        let target_id = target_id.unwrap_or_else(|| self.context.find_first_free_target());
        if target_id > YUMEDISK_MAX_USABLE_TARGET_ID {
            return Err("no-free-target".to_string());
        }

        let credentials =
            AuthCredentials::from_claim_code(claim_code).map_err(|error| error.to_string())?;
        let request = NetworkSessionRequest {
            logical_session_id: LogicalSessionId::new(u64::from(target_id)),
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
                self.network_mounts.unregister_matrix_session(target_id);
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
            self.network_mounts.unregister_matrix_session(target_id);
            error.to_string()
        })?
        .with_invalidation_handler(self.network_mounts.cleanup_marker(target_id));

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

        let disk_config = DiskConfig {
            target_id,
            disk_size_bytes: metadata.disk_size_bytes,
            read_only: metadata.read_only,
            read_split_bytes: 0,
            ..DiskConfig::default()
        };

        let mut error_text = String::new();
        /* 只给网络盘套一层抓包装饰器：记录的是 AppKernel 交给介质的系统读
        写请求，cache 内部的 LoadRemote、RMW 和回写不在这里出现，之后用
        网络抓包对比。 */
        let cached = media.cache_enabled();
        let boxed_media: Box<dyn Media> = Box::new(TracingMedia::new(
            media,
            Arc::clone(&self.disk_capture),
            target_id,
            cached,
        ));
        if !self
            .context
            .create_managed_disk(disk_config, boxed_media, Some(&mut error_text))
        {
            self.network_mounts.clear_cleanup_mark(target_id);
            if close_session_for_cleanup(&session) {
                self.network_mounts
                    .release_connection_after_session_close(&connection);
            }
            self.network_mounts.unregister_matrix_session(target_id);
            if error_text.is_empty() {
                error_text = "create-failed".to_string();
            }
            return Err(error_text);
        }

        self.network_mounts.insert(target_id, mounted.clone());

        Ok(mounted.mount_result(target_id))
    }

    pub fn remove_disk(&mut self, target_id: u32) -> AppResult<()> {
        // Stop network callbacks before asking AppKernel to join disk workers.
        // The workers can be inside Media::read_bytes/stage_write, so waiting
        // for AkRemoveDisk first would make a disconnected session stall exit.
        // 应用侧删除/拔出与 tauri 同口径：非安全删除，按 Discard 收口。
        let mounted = self.network_mounts.take(target_id);
        if let Some(mounted) = &mounted {
            mounted.shutdown();
        }

        let mut error_text = String::new();
        match self
            .context
            .cold_eject_managed_disk_with_media(target_id, Some(&mut error_text))
        {
            Ok(Some(media)) => drop(media),
            /* 目标已经不存在（例如系统先一步拆掉）也是删除成功。 */
            Ok(None) => {}
            Err(error) => {
                if let Some(mounted) = mounted {
                    let active_connection = mounted
                        .session
                        .active_connection()
                        .unwrap_or_else(|| Arc::clone(mounted.session.connection()));
                    self.network_mounts
                        .release_connection_after_session_close(&active_connection);
                    self.network_mounts.unregister_matrix_session(target_id);
                }
                if error_text.is_empty() {
                    error_text = error.as_code();
                }
                return Err(error_text);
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
        self.network_mounts.unregister_matrix_session(target_id);
        self.network_mounts.clear_cleanup_mark(target_id);
        self.disabled_targets.remove(&target_id);

        Ok(())
    }

    pub fn remove_targets(&mut self, selector: RemoveTargetSelector) -> AppResult<Vec<u32>> {
        let target_ids = match selector {
            RemoveTargetSelector::All => self
                .context
                .snapshot_managed_disks()
                .into_iter()
                .map(|disk| disk.target_id)
                .collect::<Vec<_>>(),
            RemoveTargetSelector::One(target_id) => vec![target_id],
        };

        for target_id in &target_ids {
            self.remove_disk(*target_id)?;
        }
        Ok(target_ids)
    }

    pub(super) fn remove_all_disks_for_shutdown(&mut self) {
        let target_ids = self
            .context
            .snapshot_managed_disks()
            .into_iter()
            .map(|disk| disk.target_id)
            .collect::<Vec<_>>();

        for target_id in target_ids {
            if let Ok(media) = self
                .context
                .cold_eject_managed_disk_with_media(target_id, None)
            {
                drop(media);
            }
            let _ = self.network_mounts.take(target_id);
            self.network_mounts.clear_cleanup_mark(target_id);
        }
    }

    pub fn reap_dead_network_disks(&mut self) -> AppResult<Vec<u32>> {
        let removals = self.network_mounts.cleanup_target_ids();

        let mut removed = Vec::new();
        for target_id in &removals {
            self.remove_disk(*target_id)?;
            removed.push(*target_id);
        }
        for target_id in removals {
            self.network_mounts.clear_cleanup_mark(target_id);
        }
        Ok(removed)
    }
}
