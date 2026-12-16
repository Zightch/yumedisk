use std::collections::BTreeSet;
use std::sync::Mutex;

use backend_rust::BackendContext;
use network_core::client::NetworkClientError;

use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientEvent;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkDiskKey;

use super::NETWORK_AUTH_FAILED_REASON;
use super::NETWORK_METADATA_MISMATCH_REASON;
use super::NETWORK_OPEN_FAILED_REASON;
use super::NETWORK_PROTOCOL_ERROR_REASON;
use super::NETWORK_SESSION_MISSING_REASON;
use super::cleanup;
use super::lock_network_client;
use super::session_ops;

pub fn sync_pending_events(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
) -> bool {
    sync_pending_events_with_notify(backend, runtime_store, network_client_mutex, |device_id| {
        let _ = backend.notify_managed_disk_data_changed(device_id, None);
    })
}

fn sync_pending_events_with_notify<NotifyFn>(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    mut notify_data_changed: NotifyFn,
) -> bool
where
    NotifyFn: FnMut(u32),
{
    let (events, invalidations) = {
        let network_client = lock_network_client(network_client_mutex);
        (
            network_client.drain_events(),
            network_client.drain_media_invalidations(),
        )
    };

    let mut changed = false;
    let mut data_changed_keys = BTreeSet::<(String, String)>::new();
    for event in events {
        match event {
            NetworkClientEvent::SessionTerminal {
                logical_session_id,
                error,
            } => {
                let opened_session_key = {
                    let network_client = lock_network_client(network_client_mutex);
                    network_client.find_opened_session_by_logical_session_id(logical_session_id)
                };
                if let Some(key) = opened_session_key {
                    cleanup::invalidate_runtime_by_key(
                        backend,
                        runtime_store,
                        network_client_mutex,
                        &key,
                        terminal_reason(&error),
                    );
                    changed = true;
                    continue;
                }

                let draft_item_exists = {
                    let network_client = lock_network_client(network_client_mutex);
                    network_client
                        .draft_session_by_logical_session_id(logical_session_id)
                        .is_some()
                };
                if draft_item_exists {
                    // A terminal session does not invalidate the draft.  Its claim
                    // code is the recovery material used by the next submission.
                    session_ops::unregister_session(network_client_mutex, logical_session_id);
                    changed = true;
                }
            }
            NetworkClientEvent::SessionDataChanged { logical_session_id } => {
                let key = {
                    let network_client = lock_network_client(network_client_mutex);
                    network_client.find_opened_session_by_logical_session_id(logical_session_id)
                };
                if let Some(key) = key {
                    data_changed_keys.insert((key.server_url, key.remote_disk_id));
                }
            }
        }
    }

    for local_disk_id in invalidations {
        changed |= cleanup::invalidate_runtime_by_local_disk_id(
            backend,
            runtime_store,
            network_client_mutex,
            &local_disk_id,
            NETWORK_SESSION_MISSING_REASON,
        );
    }

    for (server_url, remote_disk_id) in data_changed_keys {
        if let Some(device_id) =
            find_mounted_network_device_id(runtime_store, &server_url, &remote_disk_id)
        {
            notify_data_changed(device_id);
        }
    }

    changed |= reconcile_missing_or_dead_sessions(backend, runtime_store, network_client_mutex);

    changed
}

/// Network disks that are still Mounted/Unmounted must own a usable Auto session
/// (or an in-flight recovery). Otherwise the card lies as "未挂载" while the
/// logical connection is already gone — for example after a fault/terminal path,
/// long idle, or a missed terminal event. Eject itself keeps the session.
fn reconcile_missing_or_dead_sessions(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
) -> bool {
    let stale_keys = {
        let network_client = lock_network_client(network_client_mutex);
        runtime_store
            .runtimes()
            .filter_map(|runtime| {
                if !runtime.is_network() {
                    return None;
                }
                if matches!(
                    runtime.status(),
                    DiskRuntimeStatus::Invalid { .. } | DiskRuntimeStatus::Syncing
                ) {
                    return None;
                }
                let (server_url, remote_disk_id) = runtime.network_key()?;
                let key = NetworkDiskKey::new(server_url, remote_disk_id);
                if network_client.is_reconnecting_for_disk(&key.server_url, &key.remote_disk_id) {
                    return None;
                }
                match network_client.opened_session(&key) {
                    None => Some((key, NETWORK_SESSION_MISSING_REASON)),
                    Some(opened) if opened.session.is_closed() || opened.session.is_terminal() => {
                        Some((key, NETWORK_SESSION_MISSING_REASON))
                    }
                    Some(_) => None,
                }
            })
            .collect::<Vec<_>>()
    };

    if stale_keys.is_empty() {
        return false;
    }

    let mut changed = false;
    for (key, reason) in stale_keys {
        cleanup::invalidate_runtime_by_key(
            backend,
            runtime_store,
            network_client_mutex,
            &key,
            reason,
        );
        changed = true;
    }
    changed
}

fn terminal_reason(error: &NetworkClientError) -> &'static str {
    match error {
        NetworkClientError::UnauthorizedDisk { .. } => NETWORK_AUTH_FAILED_REASON,
        NetworkClientError::OpenRejected => NETWORK_OPEN_FAILED_REASON,
        NetworkClientError::InvalidState("reconnect_metadata_mismatch") => {
            NETWORK_METADATA_MISMATCH_REASON
        }
        NetworkClientError::Protocol(_) => NETWORK_PROTOCOL_ERROR_REASON,
        _ => NETWORK_SESSION_MISSING_REASON,
    }
}

fn find_mounted_network_device_id(
    runtime_store: &DiskRuntimeStore,
    server_url: &str,
    remote_disk_id: &str,
) -> Option<u32> {
    runtime_store.runtimes().find_map(|runtime| {
        let (runtime_server_url, runtime_remote_disk_id) = runtime.network_key()?;
        (runtime_server_url == server_url && runtime_remote_disk_id == remote_disk_id)
            .then(|| runtime.mounted_device_id())
            .flatten()
    })
}

#[cfg(test)]
mod tests {
    use std::sync::Arc;
    use std::sync::Mutex;

    use backend_rust::BackendContext;
    use network_core::client::DiskSession;
    use network_core::client::LogicalSessionId;
    use network_core::client::NetworkClientError;
    use network_core::client::SessionMetadata;
    use network_core::test_support::stage_connection;

    use super::sync_pending_events;
    use super::sync_pending_events_with_notify;
    use crate::state::disk_runtime::DiskRuntime;
    use crate::state::disk_runtime::DiskRuntimeStatus;
    use crate::state::disk_runtime::DiskRuntimeStore;
    use crate::state::network_client::NetworkClientEvent;
    use crate::state::network_client::NetworkClientState;
    use crate::state::network_client::NetworkCreateDraft;
    use crate::state::network_client::NetworkDiskKey;
    use crate::state::network_client::NetworkDraftItem;
    use crate::state::network_client::OpenedNetworkDiskSession;

    fn sample_metadata() -> SessionMetadata {
        SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id: [0; 16],
        }
    }

    fn build_session(server_url: &str, session_id: u64) -> DiskSession {
        let connection = stage_connection(server_url, session_id);
        DiskSession::new(
            Arc::clone(&connection),
            session_id,
            network_core::config::NetworkRuntimeConfigHandle::default(),
        )
        .expect("session should build")
    }

    fn build_runtime(local_disk_id: &str, server_url: &str, remote_disk_id: &str) -> DiskRuntime {
        let mut runtime = DiskRuntime::new_network(
            local_disk_id.to_string(),
            format!("network-{local_disk_id}"),
            false,
            server_url.to_string(),
            remote_disk_id.to_string(),
            "claim".to_string(),
            4096,
            false,
            false,
            false,
            0,
            false,
        );
        runtime.set_network_unmounted(4096, false);
        runtime
    }

    #[test]
    fn media_invalidation_marks_unmounted_runtime_invalid() {
        let backend = BackendContext::default();
        let network_client = NetworkClientState::default();
        let invalidate = network_client.media_invalidation_handler("disk-1");
        let network_client_mutex = Mutex::new(network_client);
        let mut runtime_store = DiskRuntimeStore::default();
        let mut runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "network-disk".to_string(),
            false,
            "zydn://127.0.0.1:9002".to_string(),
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

        invalidate();

        assert!(sync_pending_events(
            &backend,
            &mut runtime_store,
            &network_client_mutex
        ));
        assert!(matches!(
            runtime_store
                .find_runtime("disk-1")
                .expect("runtime should exist")
                .status(),
            DiskRuntimeStatus::Invalid { .. }
        ));
    }

    #[test]
    fn unknown_logical_terminal_event_is_consumed_without_runtime_damage() {
        let backend = BackendContext::default();
        let network_client_mutex = Mutex::new(NetworkClientState::default());
        {
            let network_client = network_client_mutex
                .lock()
                .expect("network client mutex should not be poisoned");
            network_client.push_test_event(NetworkClientEvent::SessionTerminal {
                logical_session_id: LogicalSessionId::new(99),
                error: NetworkClientError::SessionUnavailable,
            });
        }
        let mut runtime_store = DiskRuntimeStore::default();

        assert!(!sync_pending_events(
            &backend,
            &mut runtime_store,
            &network_client_mutex
        ));
    }

    #[test]
    fn logical_terminal_event_invalidates_only_its_opened_disk() {
        let backend = BackendContext::default();
        let server_url = "zydn://127.0.0.1:9010";
        let first_key = NetworkDiskKey::new(server_url, "A1b2C3d4E5f6G7h8");
        let second_key = NetworkDiskKey::new(server_url, "Z9y8X7w6V5u4T3s2");
        let first_session = build_session(server_url, 11);
        let second_session = build_session(server_url, 12);
        let mut network_client = NetworkClientState::default();
        network_client.insert_opened_session(OpenedNetworkDiskSession {
            logical_session_id: LogicalSessionId::new(11),
            key: first_key.clone(),
            session: first_session.clone(),
            metadata: sample_metadata(),
        });
        network_client.insert_opened_session(OpenedNetworkDiskSession {
            logical_session_id: LogicalSessionId::new(12),
            key: second_key.clone(),
            session: second_session.clone(),
            metadata: sample_metadata(),
        });
        network_client.push_test_event(NetworkClientEvent::SessionTerminal {
            logical_session_id: LogicalSessionId::new(11),
            error: NetworkClientError::UnauthorizedDisk {
                disk_id: first_key.remote_disk_id.clone(),
            },
        });
        let network_client_mutex = Mutex::new(network_client);
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(build_runtime(
            "disk-1",
            server_url,
            &first_key.remote_disk_id,
        ));
        runtime_store.insert_runtime(build_runtime(
            "disk-2",
            server_url,
            &second_key.remote_disk_id,
        ));

        assert!(sync_pending_events(
            &backend,
            &mut runtime_store,
            &network_client_mutex
        ));

        assert!(matches!(
            runtime_store
                .find_runtime("disk-1")
                .expect("first runtime should exist")
                .status(),
            DiskRuntimeStatus::Invalid { .. }
        ));
        assert!(matches!(
            runtime_store
                .find_runtime("disk-2")
                .expect("second runtime should exist")
                .status(),
            DiskRuntimeStatus::Unmounted
        ));
        let network_client = network_client_mutex
            .lock()
            .expect("network client mutex should not be poisoned");
        assert!(network_client.opened_session(&first_key).is_none());
        assert!(network_client.opened_session(&second_key).is_some());
        drop(network_client);
        first_session.close().expect("first session should close");
        second_session.close().expect("second session should close");
    }

    #[test]
    fn logical_terminal_event_keeps_the_matching_draft_item() {
        let backend = BackendContext::default();
        let server_url = "zydn://127.0.0.1:9011";
        let session = build_session(server_url, 21);
        let mut draft = NetworkCreateDraft::new("draft-1".to_string(), server_url.to_string());
        draft.insert_item(NetworkDraftItem {
            logical_session_id: LogicalSessionId::new(21),
            key: NetworkDiskKey::new(server_url, "A1b2C3d4E5f6G7h8"),
            disk_name: "draft-disk".to_string(),
            auth_material: "claim".to_string(),
            session: session.clone(),
            metadata: sample_metadata(),
        });
        let mut network_client = NetworkClientState::default();
        network_client.insert_draft(draft);
        network_client.push_test_event(NetworkClientEvent::SessionTerminal {
            logical_session_id: LogicalSessionId::new(21),
            error: NetworkClientError::OpenRejected,
        });
        let network_client_mutex = Mutex::new(network_client);

        assert!(sync_pending_events(
            &backend,
            &mut DiskRuntimeStore::default(),
            &network_client_mutex
        ));
        assert_eq!(
            network_client_mutex
                .lock()
                .expect("network client mutex should not be poisoned")
                .draft("draft-1")
                .expect("draft should remain")
                .items
                .len(),
            1
        );
        session.close().expect("draft session should close");
    }

    #[test]
    fn unmounted_runtime_without_opened_session_is_reconciled_to_invalid() {
        let backend = BackendContext::default();
        let network_client_mutex = Mutex::new(NetworkClientState::default());
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(build_runtime(
            "disk-1",
            "zydn://127.0.0.1:9013",
            "A1b2C3d4E5f6G7h8",
        ));

        assert!(sync_pending_events(
            &backend,
            &mut runtime_store,
            &network_client_mutex
        ));
        assert!(matches!(
            runtime_store
                .find_runtime("disk-1")
                .expect("runtime should exist")
                .status(),
            DiskRuntimeStatus::Invalid { reason }
                if reason == crate::network::NETWORK_SESSION_MISSING_REASON
        ));
    }

    #[test]
    fn unmounted_runtime_keeps_status_while_recovery_is_pending() {
        let backend = BackendContext::default();
        let server_url = "zydn://127.0.0.1:9014";
        let remote_disk_id = "A1b2C3d4E5f6G7h8";
        let key = NetworkDiskKey::new(server_url, remote_disk_id);
        let mut network_client = NetworkClientState::default();
        assert_eq!(network_client.request_recovery([key]), 1);
        let network_client_mutex = Mutex::new(network_client);
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(build_runtime("disk-1", server_url, remote_disk_id));

        assert!(!sync_pending_events(
            &backend,
            &mut runtime_store,
            &network_client_mutex
        ));
        assert!(matches!(
            runtime_store
                .find_runtime("disk-1")
                .expect("runtime should exist")
                .status(),
            DiskRuntimeStatus::Unmounted
        ));
    }

    #[test]
    fn unmounted_runtime_with_closed_opened_session_is_reconciled_to_invalid() {
        let backend = BackendContext::default();
        let server_url = "zydn://127.0.0.1:9015";
        let remote_disk_id = "A1b2C3d4E5f6G7h8";
        let key = NetworkDiskKey::new(server_url, remote_disk_id);
        let session = build_session(server_url, 41);
        session.close().expect("session should close");
        let mut network_client = NetworkClientState::default();
        network_client.insert_opened_session(OpenedNetworkDiskSession {
            logical_session_id: LogicalSessionId::new(41),
            key: key.clone(),
            session,
            metadata: sample_metadata(),
        });
        let network_client_mutex = Mutex::new(network_client);
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(build_runtime("disk-1", server_url, remote_disk_id));

        assert!(sync_pending_events(
            &backend,
            &mut runtime_store,
            &network_client_mutex
        ));
        assert!(matches!(
            runtime_store
                .find_runtime("disk-1")
                .expect("runtime should exist")
                .status(),
            DiskRuntimeStatus::Invalid { .. }
        ));
        let network_client = network_client_mutex
            .lock()
            .expect("network client mutex should not be poisoned");
        assert!(network_client.opened_session(&key).is_none());
    }

    #[test]
    fn data_changed_events_notify_the_matching_mounted_target_once() {
        let backend = BackendContext::default();
        let server_url = "zydn://127.0.0.1:9012";
        let remote_disk_id = "A1b2C3d4E5f6G7h8";
        let key = NetworkDiskKey::new(server_url, remote_disk_id);
        let session = build_session(server_url, 31);
        let mut network_client = NetworkClientState::default();
        network_client.insert_opened_session(OpenedNetworkDiskSession {
            logical_session_id: LogicalSessionId::new(31),
            key,
            session: session.clone(),
            metadata: sample_metadata(),
        });
        for _ in 0..2 {
            network_client.push_test_event(NetworkClientEvent::SessionDataChanged {
                logical_session_id: LogicalSessionId::new(31),
            });
        }
        let network_client_mutex = Mutex::new(network_client);
        let mut runtime_store = DiskRuntimeStore::default();
        let mut runtime = build_runtime("disk-1", server_url, remote_disk_id);
        runtime.set_mounted(71);
        runtime_store.insert_runtime(runtime);
        let mut notified = Vec::new();

        assert!(!sync_pending_events_with_notify(
            &backend,
            &mut runtime_store,
            &network_client_mutex,
            |device_id| notified.push(device_id),
        ));

        assert_eq!(notified, vec![71]);
        session.close().expect("session should close");
    }
}
