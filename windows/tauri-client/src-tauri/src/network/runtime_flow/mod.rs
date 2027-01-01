use std::sync::Arc;
use std::sync::Mutex;

use backend_rust::DiskParams;
use host_media::Media;
use host_runtime::session::SessionSlot;
use network_core::DiskSession;
use network_core::NetworkClientError;

use crate::api_error::ApiError;
use crate::backend::config_service;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::disk_runtime::RemovedDiskRuntime;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkDiskKey;

use super::NETWORK_SESSION_MISSING_REASON;
use super::cleanup;
use super::handover;
use super::lock_network_client;
use super::validation;

use host_media::CacheConfig;

/// Host diagnostic sink for the network data plane.
///
/// The shared host-media crate owns the media object; this host only supplies
/// the YDDR-backed sink. The Tauri client only builds on Windows, so the sink
/// has no non-Windows fallback branch.
#[derive(Default)]
struct TauriMediaDiagnostics;

impl host_media::MediaDiagnostics for TauriMediaDiagnostics {
    fn register_snapshot_providers(
        &self,
        session: DiskSession,
        cache: Option<cache::CacheDiagnosticHandle>,
    ) -> Box<dyn Send + Sync> {
        let registrations: crate::diagnostics::SnapshotRegistrations =
            crate::diagnostics::register_network_media_snapshot_providers(session, cache);
        Box::new(registrations)
    }

    fn record_cache_failure(
        &self,
        cache: cache::CacheDiagnosticHandle,
        error: &cache::CacheError,
        write: bool,
        offset: u64,
        length: usize,
    ) {
        crate::diagnostics::record_cache_failure(cache, error, write, offset, length);
    }

    fn record_network_io_failure(
        &self,
        session: &DiskSession,
        error: &NetworkClientError,
        write: bool,
        offset: u64,
        length: usize,
    ) {
        crate::diagnostics::record_network_io_failure(session, error, write, offset, length);
    }

    fn record_terminal_drop_decision(&self, error: &NetworkClientError) {
        crate::diagnostics::record_terminal_drop_decision(error);
    }
}

type NetworkMedia = host_media::NetworkMedia<TauriMediaDiagnostics>;

#[derive(Debug)]
pub(crate) struct NetworkMount {
    opened_session: crate::state::network_client::OpenedNetworkDiskSession,
    disk_name: String,
    configured_read_only: bool,
    cache_enabled: bool,
    compression_enabled: bool,
}

pub(crate) fn prepare_network_mount(
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    local_disk_id: &str,
) -> Result<NetworkMount, ApiError> {
    let (key, disk_name, configured_read_only, cache_enabled, compression_enabled) = {
        let runtime = runtime_store
            .find_runtime(local_disk_id)
            .ok_or_else(|| validation::disk_not_found_error(local_disk_id))?;
        if let Some(device_id) = runtime.mounted_device_id() {
            return Err(ApiError::new(
                "disk-already-mounted",
                "磁盘已经处于挂载状态",
                Some(device_id.to_string()),
            ));
        }
        if runtime.is_syncing() {
            return Err(ApiError::new(
                "disk-syncing",
                "磁盘正在同步，暂不能挂载",
                Some(local_disk_id.to_string()),
            ));
        }
        if let Some(reason) = runtime.invalid_reason() {
            return Err(ApiError::new(
                "disk-invalid",
                "磁盘当前无效，不能挂载",
                Some(reason.to_string()),
            ));
        }
        let (server_url, remote_disk_id) = runtime
            .network_key()
            .ok_or_else(|| ApiError::new("disk-not-network", "磁盘不是网络盘", None))?;
        (
            NetworkDiskKey::new(server_url, remote_disk_id),
            runtime.disk_name().to_string(),
            runtime.configured_read_only(),
            runtime.network_cache_enabled().unwrap_or(false),
            runtime.network_compression_enabled().unwrap_or(false),
        )
    };

    let opened_session = {
        let network_client = lock_network_client(network_client_mutex);
        network_client.opened_session(&key)
    };
    let Some(opened_session) = opened_session else {
        if let Some(runtime) = runtime_store.find_runtime_mut(local_disk_id) {
            runtime.set_invalid(NETWORK_SESSION_MISSING_REASON.to_string());
        }
        return Err(ApiError::new(
            "disk-invalid",
            "磁盘当前无效，不能挂载",
            Some(NETWORK_SESSION_MISSING_REASON.to_string()),
        ));
    };

    match handover::session_availability(&opened_session.session) {
        handover::SessionAvailability::Usable => {}
        handover::SessionAvailability::Reconnecting => {
            return Err(ApiError::new(
                "disk-reconnecting",
                "网络盘正在重连，请稍后再试",
                None,
            ));
        }
        handover::SessionAvailability::Unusable => {
            handover::discard_opened_session(
                network_client_mutex,
                &key,
                opened_session.logical_session_id,
            );
            if let Some(runtime) = runtime_store.find_runtime_mut(local_disk_id) {
                runtime.set_invalid(NETWORK_SESSION_MISSING_REASON.to_string());
            }
            return Err(ApiError::new(
                "disk-invalid",
                "磁盘当前无效，不能挂载",
                Some(NETWORK_SESSION_MISSING_REASON.to_string()),
            ));
        }
    }

    Ok(NetworkMount {
        opened_session,
        disk_name,
        configured_read_only,
        cache_enabled,
        compression_enabled,
    })
}

pub(crate) fn mount_network_disk(
    backend: &SessionSlot,
    catalog: &Mutex<crate::state::disk_catalog::DiskCatalogState>,
    network_client_mutex: &Mutex<NetworkClientState>,
    local_disk_id: &str,
    prepared: NetworkMount,
    profile: &Arc<Mutex<()>>,
) -> Result<u32, ApiError> {
    let NetworkMount {
        opened_session,
        disk_name,
        configured_read_only,
        cache_enabled,
        compression_enabled,
    } = prepared;
    let key = &opened_session.key;
    host_runtime::network::renegotiate_compact_profile(
        &opened_session.session,
        &opened_session.compact,
        cache_enabled,
        compression_enabled,
    )
    .map_err(|error| {
        ApiError::new(
            "disk-network-renegotiate",
            error.to_string(),
            Some(local_disk_id.to_string()),
        )
    })?;

    let mut catalog = catalog.lock().expect("disk catalog");
    let runtime_store = catalog.runtime_store_mut();
    let current = runtime_store
        .find_runtime(local_disk_id)
        .is_some_and(|runtime| {
            runtime
                .profile_update()
                .is_some_and(|now| Arc::ptr_eq(&now, profile))
                && matches!(
                    runtime.status(),
                    crate::state::disk_runtime::DiskRuntimeStatus::Unmounted
                )
                && runtime.network_cache_enabled() == Some(cache_enabled)
                && runtime.network_compression_enabled() == Some(compression_enabled)
        });
    if !current
        || !lock_network_client(network_client_mutex)
            .opened_session(key)
            .is_some_and(|now| {
                now.logical_session_id == opened_session.logical_session_id
                    && handover::session_availability(&now.session)
                        == handover::SessionAvailability::Usable
            })
    {
        return Err(ApiError::new(
            "disk-changed",
            "网络盘状态已变化，请重新挂载",
            Some(local_disk_id.to_owned()),
        ));
    }
    let media = NetworkMedia::bind(
        opened_session.session.clone(),
        configured_read_only,
        cache_enabled,
        CacheConfig::default(),
    )
    .map(|media| {
        media.with_invalidation_handler({
            let network_client = lock_network_client(network_client_mutex);
            network_client.media_invalidation_handler(opened_session.logical_session_id)
        })
    })
    .map_err(map_mount_error)?;
    let disk_config = DiskParams {
        sector_size: config_service::query_disk_sector_size_bytes(),
        read_only: configured_read_only || opened_session.metadata.read_only,
        friendly_name: disk_name,
        ..DiskParams::default()
    };
    let media: Arc<dyn Media> = Arc::new(media);
    let device_id = match backend.create_disk(disk_config, media) {
        Ok(device_id) => device_id,
        Err(failure) => {
            return Err(ApiError::new(
                "mount-disk-failed",
                "挂载磁盘失败",
                Some(failure.code),
            ));
        }
    };

    let runtime = runtime_store
        .find_runtime_mut(local_disk_id)
        .ok_or_else(|| validation::disk_not_found_error(local_disk_id))?;
    runtime.set_mounted(device_id);
    Ok(device_id)
}

pub fn eject_network_disk(
    backend: &SessionSlot,
    runtime_store: &mut DiskRuntimeStore,
    local_disk_id: &str,
    _network_client_mutex: &Mutex<NetworkClientState>,
    allow_cache_busy: bool,
) -> Result<(), ApiError> {
    let (device_id, capacity_bytes, source_read_only) = {
        let runtime = runtime_store
            .find_runtime(local_disk_id)
            .ok_or_else(|| validation::disk_not_found_error(local_disk_id))?;
        if runtime.network_key().is_none() {
            return Err(ApiError::new("disk-not-network", "磁盘不是网络盘", None));
        }
        let device_id = runtime.mounted_device_id().ok_or_else(|| {
            ApiError::new(
                "disk-not-mounted",
                "磁盘当前未挂载，不能拔出",
                Some(local_disk_id.to_string()),
            )
        })?;
        (
            device_id,
            runtime.capacity_bytes(),
            runtime.source_read_only(),
        )
    };

    if runtime_store
        .find_runtime(local_disk_id)
        .is_some_and(|r| r.adoption_pending())
    {
        return Err(ApiError::new(
            "disk-removing",
            "系统弹出尚未完成",
            Some(local_disk_id.to_owned()),
        ));
    }
    let cache_busy = backend
        .snapshot_disks()
        .into_iter()
        .find(|snapshot| snapshot.device_id == device_id)
        .is_some_and(|snapshot| crate::disk::has_unflushed_writes(&snapshot));
    if should_block_eject_for_cache(cache_busy, allow_cache_busy) {
        return Err(ApiError::new(
            "disk-cache-busy",
            "磁盘当前处于缓存状态，确认后才能拔出",
            Some(local_disk_id.to_string()),
        ));
    }

    /* 冷拔语义：不等待 cache 里的数据写回远端，连 staging 里已 ack 未提交
    的记录一起丢弃。 */
    let removed = match backend.remove_disk(device_id, backend_rust::RemovePolicy::Discard) {
        Ok(removed) => removed,
        Err(error) => {
            return Err(ApiError::new(
                "eject-disk-failed",
                "拔出磁盘失败",
                Some(error),
            ));
        }
    };

    // Eject only detaches the Windows mount. The Auto logical session stays
    // resident so the card can remain Unmounted and remount without recovery.
    // Session cleanup belongs to process exit, permanent delete commit, or fault.
    let runtime = runtime_store
        .find_runtime_mut(local_disk_id)
        .ok_or_else(|| validation::disk_not_found_error(local_disk_id))?;
    if removed {
        runtime.take_media();
    }
    runtime.set_network_unmounted(capacity_bytes, source_read_only);
    Ok(())
}

fn should_block_eject_for_cache(cache_busy: bool, allow_cache_busy: bool) -> bool {
    cache_busy && !allow_cache_busy
}

pub fn prepare_deleted_network_runtime(
    backend: &SessionSlot,
    removed_runtime: &mut RemovedDiskRuntime,
    network_client_mutex: &Mutex<NetworkClientState>,
) -> Result<(), ApiError> {
    if let Some(device_id) = removed_runtime.runtime.mounted_device_id() {
        /* 删除网络盘和冷拔一样直接丢弃：不把 staging 接管写回远端。 */
        let removed = match backend.remove_disk(device_id, backend_rust::RemovePolicy::Discard) {
            Ok(removed) => removed,
            Err(error) => {
                return Err(ApiError::new(
                    "delete-disk-failed",
                    "删除磁盘失败",
                    Some(error),
                ));
            }
        };
        if removed {
            removed_runtime.runtime.take_media();
        }
        removed_runtime.runtime.set_network_unmounted(
            removed_runtime.runtime.capacity_bytes(),
            removed_runtime.runtime.source_read_only(),
        );
    }

    // Keep the Auto session through the undo window so undo can restore a
    // remountable disk. Permanent cleanup happens in commit_deleted_network_session.
    if let Some((server_url, remote_disk_id)) = removed_runtime.runtime.network_key() {
        let key = NetworkDiskKey::new(server_url, remote_disk_id);
        lock_network_client(network_client_mutex).cancel_recovery(&key);
    }

    Ok(())
}

pub fn commit_deleted_network_session(
    removed_runtime: &RemovedDiskRuntime,
    network_client_mutex: &Mutex<NetworkClientState>,
) {
    if let Some((server_url, remote_disk_id)) = removed_runtime.runtime.network_key() {
        let key = NetworkDiskKey::new(server_url, remote_disk_id);
        cleanup::close_opened_session_for_cleanup(network_client_mutex, &key);
    }
}

fn map_mount_error(error: NetworkClientError) -> ApiError {
    ApiError::new("mount-disk-failed", "挂载磁盘失败", Some(error.to_string()))
}

#[cfg(test)]
mod tests {
    use std::sync::Mutex;

    use crate::network::test_support::open_opened_session;
    use crate::network::test_support::start_default_gateway;
    use crate::network::test_support::wait_until_reconnecting;
    use host_runtime::session::SessionSlot;
    use network_core::SessionLifecycleState;

    use super::prepare_deleted_network_runtime;
    use super::prepare_network_mount;
    use super::should_block_eject_for_cache;
    use crate::network::NETWORK_SESSION_MISSING_REASON;
    use crate::state::disk_runtime::DiskRuntime;
    use crate::state::disk_runtime::DiskRuntimeStatus;
    use crate::state::disk_runtime::DiskRuntimeStore;
    use crate::state::network_client::NetworkClientState;

    const TEST_DISK_ID: &str = "A1b2C3d4E5f6G7h8";

    #[test]
    fn mount_network_disk_marks_runtime_invalid_when_session_is_missing() {
        let network_client_mutex = Mutex::new(NetworkClientState::default());
        let mut runtime_store = DiskRuntimeStore::default();

        let mut runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "network-disk".to_string(),
            false,
            "127.0.0.1:9003".to_string(),
            "Z9y8X7w6V5u4T3s2".to_string(),
            "claim-2".to_string(),
            4096,
            false,
            false,
            false,
            false,
        );
        runtime.set_network_unmounted(4096, false);
        runtime_store.insert_runtime(runtime);

        let error = prepare_network_mount(&mut runtime_store, &network_client_mutex, "disk-1")
            .expect_err("mount should fail without live session");

        assert_eq!(error.code, "disk-invalid");
        let runtime = runtime_store
            .find_runtime("disk-1")
            .expect("runtime should exist");
        assert_eq!(
            runtime.status(),
            &DiskRuntimeStatus::Invalid {
                reason: NETWORK_SESSION_MISSING_REASON.to_string(),
            }
        );
    }

    #[test]
    fn mount_network_disk_removes_unusable_opened_session_and_marks_runtime_invalid() {
        let gateway = start_default_gateway(TEST_DISK_ID, 4096, false);
        let server_url = gateway.server_url().to_string();
        let mut network_client = NetworkClientState::default();
        let opened_session = open_opened_session(&mut network_client, &gateway, false);
        let key = opened_session.key.clone();
        let session_handle = opened_session.session.clone();
        network_client.insert_opened_session(opened_session);
        let network_client_mutex = Mutex::new(network_client);
        session_handle
            .close()
            .expect("session close should succeed before mount");

        let mut runtime_store = DiskRuntimeStore::default();
        let mut runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "network-disk".to_string(),
            false,
            server_url.clone(),
            TEST_DISK_ID.to_string(),
            gateway.claim_code().to_string(),
            4096,
            false,
            false,
            false,
            false,
        );
        runtime.set_network_unmounted(4096, false);
        runtime_store.insert_runtime(runtime);

        let error = prepare_network_mount(&mut runtime_store, &network_client_mutex, "disk-1")
            .expect_err("mount should fail when opened session is already unusable");

        assert_eq!(error.code, "disk-invalid");
        let runtime = runtime_store
            .find_runtime("disk-1")
            .expect("runtime should exist");
        assert_eq!(
            runtime.status(),
            &DiskRuntimeStatus::Invalid {
                reason: NETWORK_SESSION_MISSING_REASON.to_string(),
            }
        );

        let network_client = network_client_mutex
            .lock()
            .expect("network client mutex should not be poisoned");
        assert!(network_client.opened_session(&key).is_none());
    }

    #[test]
    fn mount_network_disk_reports_reconnecting_without_removing_the_session() {
        let gateway = start_default_gateway(TEST_DISK_ID, 4096, false);
        let server_url = gateway.server_url().to_string();
        let claim_code = gateway.claim_code().to_string();
        let mut network_client = NetworkClientState::default();
        let opened_session = open_opened_session(&mut network_client, &gateway, false);
        let key = opened_session.key.clone();
        let session_handle = opened_session.session.clone();
        network_client.insert_opened_session(opened_session);
        let network_client_mutex = Mutex::new(network_client);

        drop(gateway);
        wait_until_reconnecting(&session_handle);
        assert!(session_handle.status().reconnecting);

        let mut runtime_store = DiskRuntimeStore::default();
        let mut runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "network-disk".to_string(),
            false,
            server_url.clone(),
            TEST_DISK_ID.to_string(),
            claim_code,
            4096,
            false,
            false,
            false,
            false,
        );
        runtime.set_network_unmounted(4096, false);
        runtime_store.insert_runtime(runtime);

        let error = prepare_network_mount(&mut runtime_store, &network_client_mutex, "disk-1")
            .expect_err("mount should wait for reconnect instead of invalidating the disk");

        assert_eq!(error.code, "disk-reconnecting");
        assert!(
            runtime_store
                .find_runtime("disk-1")
                .expect("runtime should remain")
                .invalid_reason()
                .is_none()
        );
        assert!(
            network_client_mutex
                .lock()
                .expect("network client mutex should not be poisoned")
                .opened_session(&key)
                .is_some()
        );
        session_handle.close().expect("session should close");
    }

    #[test]
    fn prepare_deleted_network_runtime_keeps_session_for_undo_window() {
        let backend = SessionSlot::default();
        let gateway = start_default_gateway(TEST_DISK_ID, 4096, false);
        let server_url = gateway.server_url().to_string();
        let mut network_client = NetworkClientState::default();
        let opened_session = open_opened_session(&mut network_client, &gateway, false);
        let key = opened_session.key.clone();
        let session_handle = opened_session.session.clone();
        network_client.insert_opened_session(opened_session);
        assert_eq!(network_client.request_recovery([key.clone()]), 1);
        let network_client_mutex = Mutex::new(network_client);

        let mut runtime_store = DiskRuntimeStore::default();
        let mut runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "network-disk".to_string(),
            false,
            server_url.clone(),
            TEST_DISK_ID.to_string(),
            gateway.claim_code().to_string(),
            4096,
            false,
            false,
            false,
            false,
        );
        runtime.set_network_unmounted(4096, false);
        runtime_store.insert_runtime(runtime);

        let mut removed_runtime = runtime_store
            .remove_runtime("disk-1")
            .expect("runtime should be removable");
        prepare_deleted_network_runtime(&backend, &mut removed_runtime, &network_client_mutex)
            .expect("unmounted delete should succeed");

        assert!(!matches!(
            session_handle.status().lifecycle,
            SessionLifecycleState::Closed | SessionLifecycleState::Terminal
        ));
        assert_eq!(
            removed_runtime.runtime.status(),
            &DiskRuntimeStatus::Unmounted
        );

        {
            let network_client = network_client_mutex
                .lock()
                .expect("network client mutex should not be poisoned");
            assert!(network_client.opened_session(&key).is_some());
            assert!(network_client.pending_recoveries().is_empty());
        }

        super::commit_deleted_network_session(&removed_runtime, &network_client_mutex);

        assert_eq!(
            session_handle.status().lifecycle,
            SessionLifecycleState::Closed
        );
        let network_client = network_client_mutex
            .lock()
            .expect("network client mutex should not be poisoned");
        assert!(network_client.opened_session(&key).is_none());
    }

    #[test]
    fn prepare_deleted_network_runtime_fails_when_mounted_disk_cannot_be_removed() {
        let backend = SessionSlot::default();
        let network_client_mutex = Mutex::new(NetworkClientState::default());

        let mut runtime_store = DiskRuntimeStore::default();
        let mut runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "network-disk".to_string(),
            false,
            "127.0.0.1:9008".to_string(),
            "M1n2B3v4C5x6Z7a8".to_string(),
            "claim-3".to_string(),
            4096,
            false,
            false,
            false,
            false,
        );
        runtime.set_mounted(7);
        runtime_store.insert_runtime(runtime);

        let mut removed_runtime = runtime_store
            .remove_runtime("disk-1")
            .expect("runtime should be removable");
        let error =
            prepare_deleted_network_runtime(&backend, &mut removed_runtime, &network_client_mutex)
                .expect_err("mounted delete should fail without backend session");

        assert_eq!(error.code, "delete-disk-failed");
        assert_eq!(
            removed_runtime.runtime.status(),
            &DiskRuntimeStatus::Mounted { device_id: 7 }
        );
    }

    #[test]
    fn eject_requires_confirmation_when_cache_is_busy() {
        assert!(should_block_eject_for_cache(true, false));
    }

    #[test]
    fn confirmed_eject_is_allowed_when_cache_is_busy() {
        assert!(!should_block_eject_for_cache(true, true));
    }

    #[test]
    fn eject_is_allowed_when_cache_is_idle() {
        assert!(!should_block_eject_for_cache(false, false));
    }
}
