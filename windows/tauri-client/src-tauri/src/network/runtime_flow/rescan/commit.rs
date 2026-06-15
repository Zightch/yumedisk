use std::sync::Mutex;

use backend_rust::BackendContext;

use super::types::NetworkRescanCommitResult;
use super::types::NetworkRescanServerResolution;
use super::types::NetworkResolvedAction;
use crate::network::cleanup;
use crate::network::lock_network_client;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;

pub(crate) fn commit_network_rescan_resolution(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    resolution: NetworkRescanServerResolution,
) {
    commit_runtime_rescan_resolution_runtime_only(backend, runtime_store, &resolution);
    finalize_network_rescan_resolution_sessions(network_client_mutex, resolution);
}

pub(crate) fn commit_runtime_rescan_resolution_runtime_only(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    resolution: &NetworkRescanServerResolution,
) {
    for action in resolution.actions.iter().cloned() {
        apply_runtime_action(backend, runtime_store, action);
    }
}

pub(crate) fn finalize_network_rescan_resolution_sessions(
    network_client_mutex: &Mutex<NetworkClientState>,
    resolution: NetworkRescanServerResolution,
) {
    commit_server_actions(
        network_client_mutex,
        &resolution.server_addr,
        resolution.actions,
    );
}

fn commit_server_actions(
    network_client_mutex: &Mutex<NetworkClientState>,
    server_addr: &str,
    actions: Vec<NetworkResolvedAction>,
) {
    let (sessions_to_close, sessions_to_insert) = {
        let mut network_client = lock_network_client(network_client_mutex);
        let mut sessions_to_close = Vec::new();
        let mut sessions_to_insert = Vec::new();

        for action in &actions {
            for pending_cleanup in &action.sessions_to_cleanup {
                if pending_cleanup.remove_from_state {
                    let opened_session = network_client
                        .remove_opened_session(&pending_cleanup.opened_session.key)
                        .unwrap_or_else(|| pending_cleanup.opened_session.clone());
                    sessions_to_close.push(opened_session.session);
                } else {
                    sessions_to_close.push(pending_cleanup.opened_session.session.clone());
                }
            }

            if let NetworkRescanCommitResult::SetUnmounted {
                session_to_insert: Some(opened_session),
                ..
            } = &action.result
            {
                sessions_to_insert.push(opened_session.clone());
            }
        }

        (sessions_to_close, sessions_to_insert)
    };

    let closed_any_session = !sessions_to_close.is_empty();
    for session in sessions_to_close {
        let _ = cleanup::close_session_for_cleanup(&session);
    }

    {
        let mut network_client = lock_network_client(network_client_mutex);
        for opened_session in sessions_to_insert {
            network_client.insert_opened_session(opened_session);
        }
        if closed_any_session {
            network_client.release_connection_after_session_close(server_addr);
        }
    }
}

fn apply_runtime_action(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    action: NetworkResolvedAction,
) {
    match action.result {
        NetworkRescanCommitResult::RefreshMounted { metadata } => {
            cleanup::refresh_network_runtime(runtime_store, &action.task.local_disk_id, metadata);
        }
        NetworkRescanCommitResult::SetUnmounted { metadata, .. } => {
            cleanup::set_network_runtime_unmounted(
                backend,
                runtime_store,
                &action.task.local_disk_id,
                metadata,
            );
        }
        NetworkRescanCommitResult::Invalid { reason } => {
            cleanup::set_network_runtime_invalid(
                backend,
                runtime_store,
                &action.task.local_disk_id,
                reason,
            );
        }
    }
}
