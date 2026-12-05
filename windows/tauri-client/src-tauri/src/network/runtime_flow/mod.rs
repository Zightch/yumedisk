use std::sync::Mutex;

use backend_rust::BackendContext;
use backend_rust::DiskConfig;
use backend_rust::Media;
use network_core::client::NetworkClientError;

use crate::api_error::ApiError;
use crate::backend::config_service;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::disk_runtime::RemovedDiskRuntime;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkDiskKey;

use super::NETWORK_SESSION_MISSING_REASON;
use super::cleanup;
use super::lock_network_client;
use super::session_ops;
use super::validation;

use host_media::NetworkCacheDefaults;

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
        session: network_core::client::DiskSession,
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
        session: &network_core::client::DiskSession,
        error: &network_core::client::NetworkClientError,
        write: bool,
        offset: u64,
        length: usize,
    ) {
        crate::diagnostics::record_network_io_failure(session, error, write, offset, length);
    }

    fn record_terminal_drop_decision(&self, error: &network_core::client::NetworkClientError) {
        crate::diagnostics::record_terminal_drop_decision(error);
    }
}

type NetworkMedia = host_media::NetworkMedia<TauriMediaDiagnostics>;

pub fn mount_network_disk(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    local_disk_id: &str,
) -> Result<u32, ApiError> {
    let (key, disk_name, configured_read_only, cache_enabled, compression_enabled) = {
        let runtime = runtime_store
            .find_runtime(local_disk_id)
            .ok_or_else(|| validation::disk_not_found_error(local_disk_id))?;
        if let Some(target_id) = runtime.mounted_target_id() {
            return Err(ApiError::new(
                "disk-already-mounted",
                "磁盘已经处于挂载状态",
                Some(target_id.to_string()),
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

    if opened_session.session.try_ensure_usable().is_err() {
        if opened_session.session.runtime().is_some() && !opened_session.session.is_terminal() {
            return Err(ApiError::new(
                "disk-reconnecting",
                "网络盘正在重连，请稍后再试",
                None,
            ));
        }
        {
            let mut network_client = lock_network_client(network_client_mutex);
            let _ = network_client.remove_opened_session(&key);
        }
        session_ops::unregister_session(network_client_mutex, opened_session.logical_session_id);
        if let Some(runtime) = runtime_store.find_runtime_mut(local_disk_id) {
            runtime.set_invalid(NETWORK_SESSION_MISSING_REASON.to_string());
        }
        return Err(ApiError::new(
            "disk-invalid",
            "磁盘当前无效，不能挂载",
            Some(NETWORK_SESSION_MISSING_REASON.to_string()),
        ));
    }

    session_ops::renegotiate_compact_profile(
        &opened_session.session,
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

    let media = NetworkMedia::bind(
        key.remote_disk_id.clone(),
        opened_session.session.clone(),
        opened_session.metadata,
        configured_read_only,
        cache_enabled,
        NetworkCacheDefaults::default(),
    )
    .map(|media| {
        media.with_invalidation_handler({
            let network_client = lock_network_client(network_client_mutex);
            network_client.media_invalidation_handler(local_disk_id.to_string())
        })
    })
    .map_err(map_mount_error)?;
    let disk_config = DiskConfig {
        sector_size: config_service::query_disk_sector_size_bytes(),
        disk_size_bytes: opened_session.metadata.disk_size_bytes,
        read_only: configured_read_only || opened_session.metadata.read_only,
        // rust-cli mounts network disks without read splitting: the network
        // session already pipelines requests, and splitting here only adds
        // round trips.
        read_split_bytes: 0,
        friendly_name: disk_name,
        ..DiskConfig::default()
    };
    let boxed_media: Box<dyn Media> = Box::new(media);
    let mut error_text = String::new();
    let target_id =
        match backend.try_create_managed_disk(disk_config, boxed_media, Some(&mut error_text)) {
            Ok(target_id) => target_id,
            Err(_) => {
                return Err(ApiError::new(
                    "mount-disk-failed",
                    "挂载磁盘失败",
                    Some(error_text),
                ));
            }
        };

    let runtime = runtime_store
        .find_runtime_mut(local_disk_id)
        .ok_or_else(|| validation::disk_not_found_error(local_disk_id))?;
    runtime.set_mounted(target_id);
    Ok(target_id)
}

pub fn eject_network_disk(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    local_disk_id: &str,
    _network_client_mutex: &Mutex<NetworkClientState>,
    allow_cache_busy: bool,
) -> Result<(), ApiError> {
    let (target_id, capacity_bytes, source_read_only) = {
        let runtime = runtime_store
            .find_runtime(local_disk_id)
            .ok_or_else(|| validation::disk_not_found_error(local_disk_id))?;
        if runtime.network_key().is_none() {
            return Err(ApiError::new("disk-not-network", "磁盘不是网络盘", None));
        }
        let target_id = runtime.mounted_target_id().ok_or_else(|| {
            ApiError::new(
                "disk-not-mounted",
                "磁盘当前未挂载，不能拔出",
                Some(local_disk_id.to_string()),
            )
        })?;
        (
            target_id,
            runtime.capacity_bytes(),
            runtime.source_read_only(),
        )
    };

    let cache_busy = backend
        .snapshot_managed_disks()
        .into_iter()
        .find(|snapshot| snapshot.target_id == target_id)
        .is_some_and(|snapshot| crate::backend::disk_service::has_unflushed_writes(&snapshot));
    if should_block_eject_for_cache(cache_busy, allow_cache_busy) {
        return Err(ApiError::new(
            "disk-cache-busy",
            "磁盘当前处于缓存状态，确认后才能拔出",
            Some(local_disk_id.to_string()),
        ));
    }

    let mut error_text = String::new();
    /* 冷拔语义：不等待 cache 里的数据写回远端，连 staging 里已 ack 未提交
       的记录一起丢弃。只有这条路径用 discard 入口，普通删盘/拔盘仍接管。 */
    let media = match backend.cold_eject_managed_disk_with_media(target_id, Some(&mut error_text)) {
        Ok(media) => media,
        Err(error) => {
            if error_text.is_empty() {
                error_text = error.as_code();
            }
            return Err(ApiError::new(
                "eject-disk-failed",
                "拔出磁盘失败",
                Some(error_text),
            ));
        }
    };
    drop(media);

    // Eject only detaches the Windows mount. The Auto logical session stays
    // resident so the card can remain Unmounted and remount without recovery.
    // Session cleanup belongs to process exit, permanent delete commit, or fault.
    let runtime = runtime_store
        .find_runtime_mut(local_disk_id)
        .ok_or_else(|| validation::disk_not_found_error(local_disk_id))?;
    runtime.set_network_unmounted(capacity_bytes, source_read_only);
    Ok(())
}

fn should_block_eject_for_cache(cache_busy: bool, allow_cache_busy: bool) -> bool {
    cache_busy && !allow_cache_busy
}

pub fn prepare_deleted_network_runtime(
    backend: &BackendContext,
    removed_runtime: &mut RemovedDiskRuntime,
    network_client_mutex: &Mutex<NetworkClientState>,
) -> Result<(), ApiError> {
    if let Some(target_id) = removed_runtime.runtime.mounted_target_id() {
        let mut error_text = String::new();
        let media = match backend.remove_managed_disk_with_media(target_id, Some(&mut error_text)) {
            Ok(media) => media,
            Err(error) => {
                if error_text.is_empty() {
                    error_text = error.as_code();
                }
                return Err(ApiError::new(
                    "delete-disk-failed",
                    "删除磁盘失败",
                    Some(error_text),
                ));
            }
        };
        drop(media);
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
        let _ = cleanup::close_opened_session_for_cleanup(network_client_mutex, &key);
    }
}

fn map_mount_error(error: NetworkClientError) -> ApiError {
    ApiError::new("mount-disk-failed", "挂载磁盘失败", Some(error.to_string()))
}

#[cfg(test)]
mod tests {
    use std::net::TcpListener;
    use std::sync::Arc;
    use std::sync::Mutex;
    use std::thread;

    use backend_rust::BackendContext;
    use network_core::client::AuthCredentials;
    use network_core::client::DiskSession;
    use network_core::client::SessionMetadata;
    use network_core::test_support::stage_connection;

    use super::mount_network_disk;
    use super::prepare_deleted_network_runtime;
    use super::should_block_eject_for_cache;
    use crate::network::NETWORK_SESSION_MISSING_REASON;
    use crate::state::disk_runtime::DiskRuntime;
    use crate::state::disk_runtime::DiskRuntimeStatus;
    use crate::state::disk_runtime::DiskRuntimeStore;
    use crate::state::network_client::NetworkClientState;
    use crate::state::network_client::NetworkDiskKey;
    use crate::state::network_client::OpenedNetworkDiskSession;

    fn sample_metadata() -> SessionMetadata {
        SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id: [0; 16],
        }
    }

    fn build_opened_session(
        server_url: &str,
        remote_disk_id: &str,
        session_id: u64,
    ) -> (NetworkDiskKey, OpenedNetworkDiskSession, DiskSession) {
        let connection = stage_connection(server_url, session_id);
        let session = DiskSession::new(
            Arc::clone(&connection),
            session_id,
            network_core::config::NetworkRuntimeConfigHandle::default(),
        )
        .expect("session should build");
        let session_handle = session.clone();
        let key = NetworkDiskKey::new(server_url, remote_disk_id);
        (
            key.clone(),
            OpenedNetworkDiskSession {
                logical_session_id: network_core::client::LogicalSessionId::new(session_id),
                key,
                session,
                metadata: sample_metadata(),
            },
            session_handle,
        )
    }

    #[test]
    fn mount_network_disk_marks_runtime_invalid_when_session_is_missing() {
        let backend = BackendContext::default();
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
            0,
            false,
        );
        runtime.set_network_unmounted(4096, false);
        runtime_store.insert_runtime(runtime);

        let error = mount_network_disk(
            &backend,
            &mut runtime_store,
            &network_client_mutex,
            "disk-1",
        )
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
        let backend = BackendContext::default();
        let (key, opened_session, session_handle) =
            build_opened_session("zydn://127.0.0.1:9006", "A1b2C3d4E5f6G7h8", 17);

        let mut network_client = NetworkClientState::default();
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
            "zydn://127.0.0.1:9006".to_string(),
            "A1b2C3d4E5f6G7h8".to_string(),
            "claim-1".to_string(),
            4096,
            false,
            false,
            false,
            0,
            false,
        );
        runtime.set_network_unmounted(4096, false);
        runtime_store.insert_runtime(runtime);

        let error = mount_network_disk(
            &backend,
            &mut runtime_store,
            &network_client_mutex,
            "disk-1",
        )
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
        const CLAIM_CODE: &str =
            "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";
        let backend = BackendContext::default();
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener
            .local_addr()
            .expect("listener address should exist");
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("connection should be accepted");
            network_core::test_support::expect_client_hello(&mut stream);
            let mut byte = [0_u8; 1];
            let _ = std::io::Read::read(&mut stream, &mut byte);
        });
        let server_url = format!("zydn://{address}");
        let remote_disk_id = "A1b2C3d4E5f6G7h8";
        let connection = stage_connection(&server_url, 19);
        connection.connect().expect("connection should connect");
        let session = DiskSession::new_with_auto_reconnect(
            connection,
            19,
            network_core::config::NetworkRuntimeConfigHandle::default(),
            AuthCredentials::from_claim_code(CLAIM_CODE).expect("claim code should parse"),
            network_core::client::compact_versions_for_cache(false),
            sample_metadata(),
        )
        .expect("auto reconnect session should build");
        session.request_reconnect();
        assert!(session.is_reconnecting());

        let key = NetworkDiskKey::new(&server_url, remote_disk_id);
        let mut network_client = NetworkClientState::default();
        network_client.insert_opened_session(OpenedNetworkDiskSession {
            logical_session_id: network_core::client::LogicalSessionId::new(19),
            key: key.clone(),
            session: session.clone(),
            metadata: sample_metadata(),
        });
        let network_client_mutex = Mutex::new(network_client);
        let mut runtime_store = DiskRuntimeStore::default();
        let mut runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "network-disk".to_string(),
            false,
            server_url.clone(),
            remote_disk_id.to_string(),
            CLAIM_CODE.to_string(),
            4096,
            false,
            false,
            false,
            0,
            false,
        );
        runtime.set_network_unmounted(4096, false);
        runtime_store.insert_runtime(runtime);

        let error = mount_network_disk(
            &backend,
            &mut runtime_store,
            &network_client_mutex,
            "disk-1",
        )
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
        session.close().expect("session should close");
        server.join().expect("server should join");
    }

    #[test]
    fn prepare_deleted_network_runtime_keeps_session_for_undo_window() {
        let backend = BackendContext::default();
        let (key, opened_session, session_handle) =
            build_opened_session("zydn://127.0.0.1:9007", "Z9y8X7w6V5u4T3s2", 21);

        let mut network_client = NetworkClientState::default();
        network_client.insert_opened_session(opened_session);
        assert_eq!(network_client.request_recovery([key.clone()]), 1);
        let network_client_mutex = Mutex::new(network_client);

        let mut runtime_store = DiskRuntimeStore::default();
        let mut runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "network-disk".to_string(),
            false,
            "zydn://127.0.0.1:9007".to_string(),
            "Z9y8X7w6V5u4T3s2".to_string(),
            "claim-2".to_string(),
            4096,
            false,
            false,
            false,
            0,
            false,
        );
        runtime.set_network_unmounted(4096, false);
        runtime_store.insert_runtime(runtime);

        let mut removed_runtime = runtime_store
            .remove_runtime("disk-1")
            .expect("runtime should be removable");
        prepare_deleted_network_runtime(&backend, &mut removed_runtime, &network_client_mutex)
            .expect("unmounted delete should succeed");

        assert!(!session_handle.is_closed());
        assert!(!session_handle.is_terminal());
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

        assert!(session_handle.is_closed() || session_handle.ensure_usable().is_err());
        let network_client = network_client_mutex
            .lock()
            .expect("network client mutex should not be poisoned");
        assert!(network_client.opened_session(&key).is_none());
    }

    #[test]
    fn prepare_deleted_network_runtime_fails_when_mounted_disk_cannot_be_removed() {
        let backend = BackendContext::default();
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
            0,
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
            &DiskRuntimeStatus::Mounted { target_id: 7 }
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
