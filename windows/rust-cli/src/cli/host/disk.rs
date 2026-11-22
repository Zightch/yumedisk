use std::sync::Arc;

use backend_rust::DiskConfig;
use backend_rust::Media;
use backend_rust::YUMEDISK_MAX_TARGETS;
use backend_rust::YUMEDISK_MAX_USABLE_TARGET_ID;
use host_media::ProtogeneticMemoryMedia;
use network_core::client::AuthCredentials;
use network_core::client::LogicalSessionId;
use network_core::client::NetworkSessionRequest;
use network_core::client::ReconnectPolicy;
use network_core::client::compact_versions_for_cache;
use network_core::config::NetworkRuntimeConfigHandle;
use network_core::config::ServerUrl;

use crate::NetworkMedia;
use crate::cli::local::LocalBindingKind;

use super::CliHost;
use super::media::mib_to_bytes;
use super::media::open_raw_file_media;
use super::mount::MountedNetworkDisk;
use super::mount::close_session_for_cleanup;
use super::types::AppResult;
use super::types::CreateLocalDiskRequest;
use super::types::CreateLocalDiskSource;
use super::types::NetworkMountResult;
use super::types::RemoveSharedMemorySelector;
use super::types::RemoveTargetSelector;

impl CliHost {
    pub fn create_local_disk(&mut self, request: CreateLocalDiskRequest) -> AppResult<u32> {
        let CreateLocalDiskRequest {
            source,
            read_only,
            read_split_bytes,
            queue_depth,
            read_worker_count,
            target_id,
        } = request;
        let target_id = target_id.unwrap_or_else(|| self.context.find_first_free_target());
        if target_id >= YUMEDISK_MAX_TARGETS {
            return Err("no-free-target".to_string());
        }

        let (media, disk_size_bytes, source_read_only, binding) = match source {
            CreateLocalDiskSource::SizeMib(size_mib) => {
                let size_bytes = mib_to_bytes(size_mib)?;
                let (media, prepared_size, binding) =
                    self.shared_memory.prepare_dedicated_media(size_bytes)?;
                (
                    Box::new(media) as Box<dyn Media>,
                    prepared_size,
                    false,
                    Some(binding),
                )
            }
            CreateLocalDiskSource::ProtogeneticMemorySizeMib(size_mib) => {
                let size_bytes = mib_to_bytes(size_mib)?;
                let media =
                    ProtogeneticMemoryMedia::new(size_bytes).map_err(|error| error.to_string())?;
                (Box::new(media) as Box<dyn Media>, size_bytes, false, None)
            }
            CreateLocalDiskSource::SharedMemoryId(smid) => {
                let (media, size_bytes) = self.shared_memory.prepare_shared_media(smid)?;
                (
                    Box::new(media) as Box<dyn Media>,
                    size_bytes,
                    false,
                    Some(LocalBindingKind::Shared { smid }),
                )
            }
            CreateLocalDiskSource::FilePath(file_path) => {
                let media = open_raw_file_media(&file_path, read_only)?;
                let size_bytes = media.size_bytes();
                let source_read_only = media.read_only();
                (
                    Box::new(media) as Box<dyn Media>,
                    size_bytes,
                    source_read_only,
                    None,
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

        if let Some(binding) = binding {
            if let Err(error) = self
                .shared_memory
                .register_target_binding(target_id, binding)
            {
                let mut remove_error = String::new();
                let _ = self
                    .context
                    .remove_managed_disk_with_media(target_id, Some(&mut remove_error));
                return Err(error);
            }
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
        let media = NetworkMedia::bind(
            disk_id.clone(),
            session.clone(),
            metadata,
            false,
            cache_enabled,
            cache_defaults,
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
        let boxed_media: Box<dyn Media> = Box::new(media);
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
        let mounted = self.network_mounts.take(target_id);
        if let Some(mounted) = &mounted {
            mounted.shutdown();
        }

        let mut error_text = String::new();
        let media = self
            .context
            .remove_managed_disk_with_media(target_id, Some(&mut error_text));
        let Some(media) = media else {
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
                error_text = "remove-failed".to_string();
            }
            return Err(error_text);
        };
        drop(media);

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
        self.shared_memory.unbind_target(target_id, false);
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

    pub fn remove_shared_memory(
        &mut self,
        selector: RemoveSharedMemorySelector,
    ) -> AppResult<Vec<u64>> {
        match selector {
            RemoveSharedMemorySelector::All => self.shared_memory.remove_all_shared_memory(),
            RemoveSharedMemorySelector::One(smid) => {
                self.shared_memory.remove_shared_memory(smid)?;
                Ok(vec![smid])
            }
        }
    }

    pub(super) fn remove_all_disks_for_shutdown(&mut self) {
        let target_ids = self
            .context
            .snapshot_managed_disks()
            .into_iter()
            .map(|disk| disk.target_id)
            .collect::<Vec<_>>();

        for target_id in target_ids {
            let mut error_text = String::new();
            let media = self
                .context
                .remove_managed_disk_with_media(target_id, Some(&mut error_text));
            drop(media);
            let _ = self.network_mounts.take(target_id);
            self.network_mounts.clear_cleanup_mark(target_id);
            self.shared_memory.unbind_target(target_id, false);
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
