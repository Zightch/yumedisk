use std::collections::BTreeMap;
use std::sync::Arc;
use std::sync::Mutex;
use std::thread;
use std::time::Duration;

use backend_rust::BackendContext;
use network_core::client::NetworkClientError;
use network_core::config::NetworkRuntimeConfig;
use serde::Serialize;
use tauri::AppHandle;
use tauri::Emitter;
use tauri::Manager;

use crate::backend::persistence_service;
use crate::network::lock_network_client;
use crate::network::session_ops;
use crate::state::client_state::ClientState;
use crate::state::client_state::NetworkRecoveryCoordinator;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkDiskKey;
use crate::state::network_client::NetworkRecoveryRequest;
use crate::state::network_client::OpenedNetworkDiskSession;
use crate::workflow::runtime_disk;

const RECOVERY_RETRY_DELAY: Duration = Duration::from_secs(1);
const RECOVERY_IDLE_WAIT: Duration = Duration::from_secs(5);
pub const RUNTIME_DISKS_CHANGED_EVENT: &str = "network-runtime-changed";

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct RetryInvalidNetworkDisksResponse {
    pub accepted: bool,
    pub requested_count: usize,
}

#[derive(Debug, Clone)]
struct RecoveryTask {
    local_disk_id: String,
    key: NetworkDiskKey,
    auth_material: String,
    compression_enabled: bool,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum RecoveryResult {
    Completed,
    Retry,
}

pub(crate) fn run_worker(app: AppHandle, signal: Arc<NetworkRecoveryCoordinator>) {
    let mut wake_revision = 0;
    loop {
        let Some(state) = app.try_state::<ClientState>() else {
            return;
        };
        if state.is_exiting() {
            return;
        }
        if !state.is_app_session_ready() {
            wake_revision = signal.wait(wake_revision, RECOVERY_IDLE_WAIT);
            continue;
        }

        let pending_requests = {
            let network_client = lock_network_client(&state.network_client);
            network_client.pending_recoveries()
        };
        if pending_requests.is_empty() {
            wake_revision = signal.wait(wake_revision, RECOVERY_IDLE_WAIT);
            continue;
        }

        let groups = group_pending_requests(pending_requests);
        let should_retry = thread::scope(|scope| {
            let mut handles = Vec::with_capacity(groups.len());
            for (server_url, requests) in groups {
                let app = app.clone();
                let state = &*state;
                handles.push(
                    scope.spawn(move || recover_endpoint_group(&app, state, &server_url, requests)),
                );
            }
            let mut should_retry = false;
            for handle in handles {
                match handle.join() {
                    Ok(group_should_retry) => should_retry |= group_should_retry,
                    Err(_) => {
                        eprintln!("network recovery endpoint worker panicked");
                        should_retry = true;
                    }
                }
            }
            should_retry
        });

        if should_retry {
            wake_revision = signal.wait(wake_revision, RECOVERY_RETRY_DELAY);
        }
    }
}

fn recover_endpoint_group(
    app: &AppHandle,
    state: &ClientState,
    server_url: &str,
    requests: Vec<NetworkRecoveryRequest>,
) -> bool {
    if state.is_exiting() {
        return false;
    }

    let mut needs_endpoint = Vec::new();
    let mut should_retry = false;
    for request in requests {
        if endpoint_acquire_needed(&state.network_client, &request.key) {
            needs_endpoint.push(request);
            continue;
        }
        match recover_one(
            &state.backend,
            &state.disk_catalog,
            &state.network_client,
            &request,
        ) {
            Ok(RecoveryResult::Completed) => {
                let _ = app.emit(RUNTIME_DISKS_CHANGED_EVENT, ());
            }
            Ok(RecoveryResult::Retry) => should_retry = true,
            Err(error) => {
                eprintln!("network recovery worker failed: {error}");
                should_retry = true;
            }
        }
    }

    if needs_endpoint.is_empty() {
        return should_retry;
    }

    let parsed_server_url = match network_core::config::ServerUrl::parse(server_url) {
        Ok(server_url) => server_url,
        Err(error) => {
            eprintln!("network recovery server URL failed: {error}");
            let invalid_error = NetworkClientError::InvalidArgument("server_url");
            for request in needs_endpoint {
                mark_request_invalid(state, &request, &invalid_error);
                let _ = app.emit(RUNTIME_DISKS_CHANGED_EVENT, ());
            }
            return should_retry;
        }
    };
    let endpoint_lease =
        match session_ops::acquire_endpoint_lease(&state.network_client, &parsed_server_url) {
            Ok(lease) => lease,
            Err(error) if is_retryable(&error) => return true,
            Err(error) => {
                for request in needs_endpoint {
                    mark_request_invalid(state, &request, &error);
                    let _ = app.emit(RUNTIME_DISKS_CHANGED_EVENT, ());
                }
                return should_retry;
            }
        };

    // Keep this lease until every logical session for the endpoint has had its
    // attempt. A failed item cannot release the shared physical connection
    // before the next item reuses it.
    let _endpoint_lease = endpoint_lease;
    for request in needs_endpoint {
        if state.is_exiting() {
            return false;
        }
        match recover_one(
            &state.backend,
            &state.disk_catalog,
            &state.network_client,
            &request,
        ) {
            Ok(RecoveryResult::Completed) => {
                let _ = app.emit(RUNTIME_DISKS_CHANGED_EVENT, ());
            }
            Ok(RecoveryResult::Retry) => should_retry = true,
            Err(error) => {
                eprintln!("network recovery worker failed: {error}");
                should_retry = true;
            }
        }
    }
    should_retry
}

pub fn initialize_after_app_session_ready(app: &AppHandle, state: &ClientState) {
    state.start_network_recovery_worker(app.clone());

    let keys = {
        let disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        disk_catalog
            .runtime_store()
            .runtimes()
            .filter_map(|runtime| runtime.network_key())
            .map(|(server_url, remote_disk_id)| NetworkDiskKey::new(server_url, remote_disk_id))
            .collect::<Vec<_>>()
    };
    request_recovery_keys(state, keys);

    if state.take_deferred_retry_invalid_network_disks() {
        request_invalid_network_disks(state);
    }
    state.wake_network_recovery();
}

pub fn request_retry_invalid_network_disks(
    app: &AppHandle,
    state: &ClientState,
) -> RetryInvalidNetworkDisksResponse {
    if !state.is_app_session_ready() {
        state.defer_retry_invalid_network_disks();
        return RetryInvalidNetworkDisksResponse {
            accepted: true,
            requested_count: 0,
        };
    }

    state.start_network_recovery_worker(app.clone());
    let requested_count = request_invalid_network_disks(state);
    let _ = app.emit(RUNTIME_DISKS_CHANGED_EVENT, ());
    RetryInvalidNetworkDisksResponse {
        accepted: true,
        requested_count,
    }
}

fn request_invalid_network_disks(state: &ClientState) -> usize {
    request_invalid_network_disks_for_endpoint_inner(state, None)
}

pub fn request_invalid_network_disks_for_endpoint(state: &ClientState, server_url: &str) -> usize {
    request_invalid_network_disks_for_endpoint_inner(state, Some(server_url))
}

fn request_invalid_network_disks_for_endpoint_inner(
    state: &ClientState,
    server_url: Option<&str>,
) -> usize {
    let keys = {
        let disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        disk_catalog
            .runtime_store()
            .runtimes()
            .filter(|runtime| {
                runtime.is_network()
                    && matches!(runtime.status(), DiskRuntimeStatus::Invalid { .. })
                    && server_url.is_none_or(|server_url| runtime.server_url() == Some(server_url))
            })
            .filter_map(|runtime| runtime.network_key())
            .map(|(server_url, remote_disk_id)| NetworkDiskKey::new(server_url, remote_disk_id))
            .collect::<Vec<_>>()
    };
    request_recovery_keys(state, keys)
}

fn request_recovery_keys(state: &ClientState, keys: Vec<NetworkDiskKey>) -> usize {
    let requested_count = {
        let mut network_client = lock_network_client(&state.network_client);
        network_client.request_recovery(keys)
    };
    if requested_count > 0 {
        state.wake_network_recovery();
    }
    requested_count
}

fn recover_one(
    backend: &BackendContext,
    disk_catalog_mutex: &Mutex<crate::state::disk_catalog::DiskCatalogState>,
    network_client_mutex: &Mutex<NetworkClientState>,
    request: &NetworkRecoveryRequest,
) -> Result<RecoveryResult, String> {
    let Some(task) = collect_task(disk_catalog_mutex, &request.key) else {
        finish_recovery(network_client_mutex, request);
        return Ok(RecoveryResult::Completed);
    };

    let existing = {
        let network_client = lock_network_client(network_client_mutex);
        network_client.opened_session(&task.key)
    };
    if let Some(existing) = existing {
        if existing.session.is_reconnecting() {
            return Ok(RecoveryResult::Retry);
        }
        if existing.session.try_ensure_usable().is_ok() {
            return Ok(complete_runtime(
                backend,
                disk_catalog_mutex,
                network_client_mutex,
                request,
                &task,
                existing.logical_session_id,
                existing.metadata,
                true,
            ));
        }

        {
            let mut network_client = lock_network_client(network_client_mutex);
            network_client
                .remove_opened_session_if_logical_id(&task.key, existing.logical_session_id);
        }
        session_ops::unregister_session(network_client_mutex, existing.logical_session_id);
    }

    let server_url = network_core::config::ServerUrl::parse(&task.key.server_url)
        .map_err(|error| format!("invalid server URL: {error}"))?;
    let opened = match session_ops::open_session(
        network_client_mutex,
        server_url,
        &task.auth_material,
        NetworkRuntimeConfig {
            compression_enabled: task.compression_enabled,
        },
    ) {
        Ok(opened) => opened,
        Err(error) if is_retryable(&error) => return Ok(RecoveryResult::Retry),
        Err(error) => {
            mark_invalid_request(
                backend,
                disk_catalog_mutex,
                network_client_mutex,
                request,
                &task,
                &error,
            );
            return Ok(RecoveryResult::Completed);
        }
    };

    if opened.disk_id != task.key.remote_disk_id {
        session_ops::unregister_session(network_client_mutex, opened.logical_session_id);
        mark_invalid_request(
            backend,
            disk_catalog_mutex,
            network_client_mutex,
            request,
            &task,
            &NetworkClientError::UnauthorizedDisk {
                disk_id: opened.disk_id,
            },
        );
        return Ok(RecoveryResult::Completed);
    }

    let opened_session = OpenedNetworkDiskSession {
        logical_session_id: opened.logical_session_id,
        key: task.key.clone(),
        session: opened.session,
        metadata: opened.metadata,
    };
    let opened_logical_session_id = opened_session.logical_session_id;
    let metadata = opened_session.metadata;
    let accepted = {
        let mut network_client = lock_network_client(network_client_mutex);
        network_client.insert_recovered_session_if_requested(request, opened_session)
    };
    if !accepted {
        session_ops::unregister_session(network_client_mutex, opened_logical_session_id);
        finish_recovery(network_client_mutex, request);
        return Ok(RecoveryResult::Completed);
    }

    Ok(complete_runtime(
        backend,
        disk_catalog_mutex,
        network_client_mutex,
        request,
        &task,
        opened_logical_session_id,
        metadata,
        false,
    ))
}

fn collect_task(
    disk_catalog_mutex: &Mutex<crate::state::disk_catalog::DiskCatalogState>,
    key: &NetworkDiskKey,
) -> Option<RecoveryTask> {
    let disk_catalog = disk_catalog_mutex
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    disk_catalog.runtime_store().runtimes().find_map(|runtime| {
        let (server_url, remote_disk_id) = runtime.network_key()?;
        if server_url != key.server_url || remote_disk_id != key.remote_disk_id {
            return None;
        }
        Some(RecoveryTask {
            local_disk_id: runtime.local_disk_id().to_string(),
            key: key.clone(),
            auth_material: runtime.auth_material()?.to_string(),
            compression_enabled: runtime.network_compression_enabled()?,
        })
    })
}

fn endpoint_acquire_needed(
    network_client_mutex: &Mutex<NetworkClientState>,
    key: &NetworkDiskKey,
) -> bool {
    let network_client = lock_network_client(network_client_mutex);
    network_client
        .opened_session(key)
        .is_none_or(|opened| opened.session.is_closed() || opened.session.is_terminal())
}

fn group_pending_requests(
    requests: impl IntoIterator<Item = NetworkRecoveryRequest>,
) -> BTreeMap<String, Vec<NetworkRecoveryRequest>> {
    let mut groups = BTreeMap::<String, Vec<NetworkRecoveryRequest>>::new();
    for request in requests {
        groups
            .entry(request.key.server_url.clone())
            .or_default()
            .push(request);
    }
    groups
}

fn complete_runtime(
    backend: &BackendContext,
    disk_catalog_mutex: &Mutex<crate::state::disk_catalog::DiskCatalogState>,
    network_client_mutex: &Mutex<NetworkClientState>,
    request: &NetworkRecoveryRequest,
    task: &RecoveryTask,
    logical_session_id: network_core::client::LogicalSessionId,
    metadata: network_core::client::SessionMetadata,
    preserve_mounted: bool,
) -> RecoveryResult {
    let should_mount = {
        let mut disk_catalog = disk_catalog_mutex
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        let request_is_current = {
            let mut network_client = lock_network_client(network_client_mutex);
            network_client.finish_recovery(request)
        };
        if !request_is_current {
            None
        } else {
            match disk_catalog
                .runtime_store_mut()
                .find_runtime_mut(&task.local_disk_id)
            {
                Some(runtime)
                    if runtime
                        .network_key()
                        .is_some_and(|(server_url, remote_disk_id)| {
                            server_url == task.key.server_url
                                && remote_disk_id == task.key.remote_disk_id
                        }) =>
                {
                    Some(apply_recovered_runtime(runtime, metadata, preserve_mounted))
                }
                _ => None,
            }
        }
    };
    let Some(should_mount) = should_mount else {
        discard_recovered_session_if_stale(network_client_mutex, task, logical_session_id);
        return RecoveryResult::Completed;
    };

    if should_mount {
        let mut disk_catalog = disk_catalog_mutex
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        if let Err(error) = runtime_disk::mount_disk(
            backend,
            disk_catalog.runtime_store_mut(),
            network_client_mutex,
            &task.local_disk_id,
        ) {
            eprintln!("network recovery auto-mount failed: {}", error.message);
        }
    }

    let mut disk_catalog = disk_catalog_mutex
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    if let Err(error) =
        persistence_service::save_client_state(backend, disk_catalog.runtime_store_mut())
    {
        eprintln!("network recovery state save failed: {}", error.message);
    }
    RecoveryResult::Completed
}

fn apply_recovered_runtime(
    runtime: &mut crate::state::disk_runtime::DiskRuntime,
    metadata: network_core::client::SessionMetadata,
    preserve_mounted: bool,
) -> bool {
    if preserve_mounted && runtime.mounted_target_id().is_some() {
        runtime.refresh_network_metadata(metadata.disk_size_bytes, metadata.read_only);
        return false;
    }

    runtime.set_network_unmounted(metadata.disk_size_bytes, metadata.read_only);
    runtime.auto_mount()
}

fn mark_invalid_request(
    backend: &BackendContext,
    disk_catalog_mutex: &Mutex<crate::state::disk_catalog::DiskCatalogState>,
    network_client_mutex: &Mutex<NetworkClientState>,
    request: &NetworkRecoveryRequest,
    task: &RecoveryTask,
    error: &NetworkClientError,
) {
    let mut disk_catalog = disk_catalog_mutex
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    let request_is_current = {
        let mut network_client = lock_network_client(network_client_mutex);
        network_client.finish_recovery(request)
    };
    if !request_is_current {
        return;
    }
    let is_current = disk_catalog
        .runtime_store()
        .find_runtime(&task.local_disk_id)
        .and_then(|runtime| runtime.network_key())
        .is_some_and(|(server_url, remote_disk_id)| {
            server_url == task.key.server_url && remote_disk_id == task.key.remote_disk_id
        });
    if !is_current {
        return;
    }
    crate::network::cleanup::set_network_runtime_invalid(
        backend,
        disk_catalog.runtime_store_mut(),
        &task.local_disk_id,
        recovery_reason(error),
    );
    if let Err(save_error) =
        persistence_service::save_client_state(backend, disk_catalog.runtime_store_mut())
    {
        eprintln!(
            "network recovery invalid-state save failed: {}",
            save_error.message
        );
    }
}

fn mark_request_invalid(
    state: &ClientState,
    request: &NetworkRecoveryRequest,
    error: &NetworkClientError,
) {
    let Some(task) = collect_task(&state.disk_catalog, &request.key) else {
        finish_recovery(&state.network_client, request);
        return;
    };
    mark_invalid_request(
        &state.backend,
        &state.disk_catalog,
        &state.network_client,
        request,
        &task,
        error,
    );
}

fn discard_recovered_session_if_stale(
    network_client_mutex: &Mutex<NetworkClientState>,
    task: &RecoveryTask,
    logical_session_id: network_core::client::LogicalSessionId,
) {
    let logical_session_id = {
        let mut network_client = lock_network_client(network_client_mutex);
        network_client
            .remove_opened_session_if_logical_id(&task.key, logical_session_id)
            .map(|session| session.logical_session_id)
    };
    if let Some(logical_session_id) = logical_session_id {
        session_ops::unregister_session(network_client_mutex, logical_session_id);
    }
}

fn finish_recovery(
    network_client_mutex: &Mutex<NetworkClientState>,
    request: &NetworkRecoveryRequest,
) {
    let mut network_client = lock_network_client(network_client_mutex);
    network_client.finish_recovery(request);
}

fn is_retryable(error: &NetworkClientError) -> bool {
    matches!(
        error,
        NetworkClientError::SessionUnavailable | NetworkClientError::Transport(_)
    )
}

fn recovery_reason(error: &NetworkClientError) -> &'static str {
    match error {
        NetworkClientError::UnauthorizedDisk { .. } => crate::network::NETWORK_AUTH_FAILED_REASON,
        NetworkClientError::OpenRejected => crate::network::NETWORK_OPEN_FAILED_REASON,
        NetworkClientError::InvalidState("reconnect_metadata_mismatch") => {
            crate::network::NETWORK_METADATA_MISMATCH_REASON
        }
        NetworkClientError::Protocol(_) => crate::network::NETWORK_PROTOCOL_ERROR_REASON,
        _ => crate::network::NETWORK_CONNECTION_UNAVAILABLE_REASON,
    }
}

#[cfg(test)]
mod tests {
    use super::apply_recovered_runtime;
    use super::endpoint_acquire_needed;
    use super::group_pending_requests;
    use super::request_invalid_network_disks_for_endpoint;
    use network_core::client::DiskSession;
    use network_core::client::SessionMetadata;
    use network_core::test_support::stage_connection;
    use std::sync::Arc;
    use std::sync::Mutex;

    use crate::state::client_state::ClientState;
    use crate::state::disk_runtime::DiskRuntime;
    use crate::state::disk_runtime::DiskRuntimeStatus;
    use crate::state::network_client::NetworkClientState;
    use crate::state::network_client::NetworkDiskKey;
    use crate::state::network_client::NetworkRecoveryRequest;
    use crate::state::network_client::OpenedNetworkDiskSession;

    #[test]
    fn pending_keys_are_grouped_by_endpoint() {
        let first = NetworkDiskKey::new("zydn://b.test:9736", "disk-b");
        let second = NetworkDiskKey::new("zydn://a.test:9736", "disk-a");
        let third = NetworkDiskKey::new("zydn://b.test:9736", "disk-a");

        let groups = group_pending_requests([
            NetworkRecoveryRequest {
                key: first.clone(),
                revision: 1,
            },
            NetworkRecoveryRequest {
                key: second.clone(),
                revision: 2,
            },
            NetworkRecoveryRequest {
                key: third.clone(),
                revision: 3,
            },
        ]);

        assert_eq!(groups.len(), 2);
        assert_eq!(
            groups["zydn://a.test:9736"]
                .iter()
                .map(|request| request.key.clone())
                .collect::<Vec<_>>(),
            vec![second]
        );
        assert_eq!(
            groups["zydn://b.test:9736"]
                .iter()
                .map(|request| request.key.clone())
                .collect::<Vec<_>>(),
            vec![first, third]
        );
    }

    #[test]
    fn endpoint_lease_is_only_needed_without_a_live_session() {
        let server_url = "zydn://127.0.0.1:9741";
        let key = NetworkDiskKey::new(server_url, "A1b2C3d4E5f6G7h8");
        let connection = stage_connection(server_url, 11);
        let session = DiskSession::new(
            Arc::clone(&connection),
            11,
            network_core::config::NetworkRuntimeConfigHandle::default(),
        )
        .expect("session should build");
        let network_client = Mutex::new(NetworkClientState::default());
        network_client
            .lock()
            .expect("network client mutex should not be poisoned")
            .insert_opened_session(OpenedNetworkDiskSession {
                logical_session_id: network_core::client::LogicalSessionId::new(11),
                key: key.clone(),
                session: session.clone(),
                metadata: network_core::client::SessionMetadata {
                    disk_size_bytes: 4096,
                    read_only: false,
                    backend_id: [0; 16],
                },
            });

        assert!(!endpoint_acquire_needed(&network_client, &key));
        session.close().expect("session should close");
        assert!(endpoint_acquire_needed(&network_client, &key));
    }

    #[test]
    fn recovery_preserves_a_mounted_runtime() {
        let mut runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "network-disk".to_string(),
            false,
            "zydn://127.0.0.1:9742".to_string(),
            "A1b2C3d4E5f6G7h8".to_string(),
            "claim".to_string(),
            4096,
            false,
            false,
            false,
            0,
            false,
        );
        runtime.set_mounted(71);

        let should_mount = apply_recovered_runtime(
            &mut runtime,
            SessionMetadata {
                disk_size_bytes: 8192,
                read_only: true,
                backend_id: [0; 16],
            },
            true,
        );

        assert!(!should_mount);
        assert_eq!(runtime.mounted_target_id(), Some(71));
        assert_eq!(runtime.capacity_bytes(), 8192);
        assert!(runtime.source_read_only());
    }

    #[test]
    fn invalid_recovery_request_is_limited_to_one_endpoint() {
        let state = ClientState::default();
        {
            let mut disk_catalog = state
                .disk_catalog
                .lock()
                .expect("disk catalog mutex should not be poisoned");
            disk_catalog
                .runtime_store_mut()
                .insert_runtime(DiskRuntime::new_network(
                    "disk-1".to_string(),
                    "invalid-a".to_string(),
                    false,
                    "zydn://127.0.0.1:9743".to_string(),
                    "disk-a".to_string(),
                    "claim-a".to_string(),
                    4096,
                    false,
                    false,
                    false,
                    0,
                    false,
                ));
            disk_catalog
                .runtime_store_mut()
                .insert_runtime(DiskRuntime::new_network(
                    "disk-2".to_string(),
                    "invalid-b".to_string(),
                    false,
                    "zydn://127.0.0.1:9744".to_string(),
                    "disk-b".to_string(),
                    "claim-b".to_string(),
                    4096,
                    false,
                    false,
                    false,
                    0,
                    false,
                ));
            let runtime = disk_catalog
                .runtime_store_mut()
                .find_runtime_mut("disk-1")
                .expect("first runtime should exist");
            runtime.set_network_unmounted(4096, false);
            runtime.set_network_invalid("terminal".to_string());
            assert!(matches!(
                runtime.status(),
                DiskRuntimeStatus::Invalid { .. }
            ));
        }

        assert_eq!(
            request_invalid_network_disks_for_endpoint(&state, "zydn://127.0.0.1:9743"),
            1
        );
        let network_client = state
            .network_client
            .lock()
            .expect("network client mutex should not be poisoned");
        let pending = network_client.pending_recoveries();
        assert_eq!(pending.len(), 1);
        assert_eq!(pending[0].key.server_url, "zydn://127.0.0.1:9743");
    }
}
