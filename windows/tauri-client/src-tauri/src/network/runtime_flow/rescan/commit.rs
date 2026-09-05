use std::sync::Mutex;

use backend_rust::BackendContext;

use super::types::NetworkRescanCommitResult;
use super::types::NetworkRescanServerResolution;
use super::types::NetworkResolvedAction;
use crate::network::cleanup;
use crate::network::lock_network_client;
use crate::network::session_ops;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;

#[cfg(test)]
pub(crate) fn commit_network_rescan_resolution(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    resolution: NetworkRescanServerResolution,
) {
    commit_runtime_rescan_resolution_runtime_only(backend, runtime_store, &resolution);
    finalize_network_rescan_resolution_sessions(runtime_store, network_client_mutex, resolution);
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
    runtime_store: &DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    resolution: NetworkRescanServerResolution,
) {
    commit_server_actions(runtime_store, network_client_mutex, resolution.actions);
}

fn commit_server_actions(
    runtime_store: &DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    actions: Vec<NetworkResolvedAction>,
) {
    let (sessions_to_close, sessions_to_insert) = {
        let mut network_client = lock_network_client(network_client_mutex);
        let accept_results = !network_client.shutdown_started();
        let mut sessions_to_close = Vec::new();
        let mut sessions_to_insert = Vec::new();

        for action in &actions {
            let action_is_current = accept_results && action_matches_runtime(runtime_store, action);
            for pending_cleanup in &action.sessions_to_cleanup {
                if action_is_current && pending_cleanup.remove_from_state {
                    let opened_session = network_client
                        .remove_opened_session_if_logical_id(
                            &pending_cleanup.opened_session.key,
                            pending_cleanup.opened_session.logical_session_id,
                        )
                        .unwrap_or_else(|| pending_cleanup.opened_session.clone());
                    sessions_to_close.push(opened_session.logical_session_id);
                } else {
                    sessions_to_close.push(pending_cleanup.opened_session.logical_session_id);
                }
            }

            if let NetworkRescanCommitResult::SetUnmounted {
                session_to_insert: Some(opened_session),
                ..
            } = &action.result
            {
                if action_is_current && network_client.opened_session(&opened_session.key).is_none()
                {
                    sessions_to_insert.push(opened_session.clone());
                } else {
                    sessions_to_close.push(opened_session.logical_session_id);
                }
            }
        }

        (sessions_to_close, sessions_to_insert)
    };

    for logical_session_id in sessions_to_close {
        session_ops::unregister_session(network_client_mutex, logical_session_id);
    }

    {
        let mut network_client = lock_network_client(network_client_mutex);
        for opened_session in sessions_to_insert {
            network_client.insert_opened_session(opened_session);
        }
    }
}

fn action_matches_runtime(
    runtime_store: &DiskRuntimeStore,
    action: &NetworkResolvedAction,
) -> bool {
    runtime_store
        .find_runtime(&action.task.local_disk_id)
        .and_then(|runtime| runtime.network_key())
        .is_some_and(|(server_url, remote_disk_id)| {
            server_url == action.task.server_url && remote_disk_id == action.task.remote_disk_id
        })
}

fn apply_runtime_action(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    action: NetworkResolvedAction,
) {
    if !action_matches_runtime(runtime_store, &action) {
        return;
    }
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
