use std::sync::Mutex;

use host_runtime::session::SessionSlot;
use network_core::NetworkClientError;
use network_core::SessionLifecycleState;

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

pub fn sync_pending_events(
    backend: &SessionSlot,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
) -> bool {
    sync_pending_events_with_notify(backend, runtime_store, network_client_mutex, |device_id| {
        backend.notify_data_changed(device_id).is_ok()
    })
}

fn sync_pending_events_with_notify<NotifyFn>(
    backend: &SessionSlot,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    mut notify_data_changed: NotifyFn,
) -> bool
where
    NotifyFn: FnMut(u32) -> bool,
{
    let events = lock_network_client(network_client_mutex).drain_events();
    let mut changed = false;
    let mut invalidations = std::collections::HashSet::new();
    let mut data_changes = std::collections::HashSet::new();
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
                    changed |= cleanup::invalidate_runtime_by_key(
                        backend,
                        runtime_store,
                        network_client_mutex,
                        &key,
                        terminal_reason(&error),
                    );
                    continue;
                }

                let draft_session = {
                    let network_client = lock_network_client(network_client_mutex);
                    network_client.draft_session_by_logical_session_id(logical_session_id)
                };
                if let Some(draft_session) = draft_session {
                    // A terminal session does not invalidate the draft.  Its claim
                    // code is the recovery material used by the next submission.
                    let _ = draft_session.close();
                    changed = true;
                }
            }
            NetworkClientEvent::MediaInvalidated { logical_session_id } => {
                invalidations.insert(logical_session_id);
            }
            NetworkClientEvent::SessionDataChanged { logical_session_id } => {
                data_changes.insert(logical_session_id);
            }
        }
    }

    // 先处理带原因的终态，再按会话身份匹配其余事件。旧介质的回调不能影响重建后的会话。
    let current_key = |id| {
        lock_network_client(network_client_mutex).find_opened_session_by_logical_session_id(id)
    };
    for id in invalidations {
        if let Some(key) = current_key(id) {
            changed |= cleanup::invalidate_runtime_by_key(
                backend,
                runtime_store,
                network_client_mutex,
                &key,
                NETWORK_SESSION_MISSING_REASON,
            );
        }
    }

    for logical_session_id in data_changes {
        if let Some(key) = current_key(logical_session_id)
            && let Some(device_id) =
                find_mounted_network_device_id(runtime_store, &key.server_url, &key.remote_disk_id)
            && !notify_data_changed(device_id)
        {
            lock_network_client(network_client_mutex)
                .push_event(NetworkClientEvent::SessionDataChanged { logical_session_id });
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
    backend: &SessionSlot,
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
                    Some(opened)
                        if matches!(
                            opened.session.status().lifecycle,
                            SessionLifecycleState::Closed | SessionLifecycleState::Terminal
                        ) =>
                    {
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
        changed |= cleanup::invalidate_runtime_by_key(
            backend,
            runtime_store,
            network_client_mutex,
            &key,
            reason,
        );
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
    use std::sync::Mutex;

    use crate::network::test_support::open_test_session;
    use crate::network::test_support::start_default_gateway;
    use crate::network::test_support::start_gateway;
    use host_runtime::session::SessionSlot;
    use network_core::DiskSession;
    use network_core::LogicalSessionId;
    use network_core::NetworkClientError;
    use network_core::SessionMetadata;
    use network_core::test_support::MockGateway;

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

    const TEST_DISK_ID: &str = "A1b2C3d4E5f6G7h8";
    const TEST_CLAIM_CODE: &str =
        "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";

    fn sample_metadata() -> SessionMetadata {
        SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id: [0; 16],
        }
    }

    fn insert_opened(
        network_client: &mut NetworkClientState,
        gateway: &MockGateway,
        key: NetworkDiskKey,
    ) -> DiskSession {
        let opened = open_test_session(network_client, gateway, false);
        let handle = opened.session.clone();
        network_client.insert_opened_session(OpenedNetworkDiskSession {
            logical_session_id: opened.logical_session_id,
            key,
            session: opened.session,
            metadata: opened.metadata,
            compact: opened.compact,
        });
        handle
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
            false,
        );
        runtime.set_network_unmounted(4096, false);
        runtime
    }

    #[test]
    fn only_the_current_media_can_invalidate_the_runtime() {
        let backend = SessionSlot::default();
        let gateway = start_default_gateway("ABCDEFGHIJKLMNOP", 4096, false);
        let server = gateway.server_url().to_string();
        let key = NetworkDiskKey::new(server.as_str(), gateway.disk_id());
        let mut client = NetworkClientState::default();
        let old = insert_opened(&mut client, &gateway, key.clone());
        let stale = client.media_invalidation_handler(old.logical_session_id());
        client.remove_opened_session(&key);
        old.close().unwrap();
        let new = insert_opened(&mut client, &gateway, key.clone());
        let current = client.media_invalidation_handler(new.logical_session_id());
        let network = Mutex::new(client);
        let mut store = DiskRuntimeStore::default();
        store.insert_runtime(build_runtime("disk-1", &server, &key.remote_disk_id));
        stale();
        assert!(!sync_pending_events(&backend, &mut store, &network));
        assert!(new.status().connection_available);
        current();
        current();
        assert!(sync_pending_events(&backend, &mut store, &network));
        assert!(matches!(
            store.find_runtime("disk-1").unwrap().status(),
            DiskRuntimeStatus::Invalid { .. }
        ));
        assert!(!sync_pending_events(&backend, &mut store, &network));
    }

    #[test]
    fn unknown_logical_terminal_event_is_consumed_without_runtime_damage() {
        let backend = SessionSlot::default();
        let network_client_mutex = Mutex::new(NetworkClientState::default());
        {
            let network_client = network_client_mutex
                .lock()
                .expect("network client mutex should not be poisoned");
            network_client.push_event(NetworkClientEvent::SessionTerminal {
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
        let backend = SessionSlot::default();
        let gateway = start_default_gateway("ABCDEFGHIJKLMNOP", 4096, false);
        let server_url = gateway.server_url().to_string();
        let first_key = NetworkDiskKey::new(server_url.as_str(), "A1b2C3d4E5f6G7h8");
        let second_key = NetworkDiskKey::new(server_url.as_str(), "Z9y8X7w6V5u4T3s2");
        let mut network_client = NetworkClientState::default();
        let first_session = insert_opened(&mut network_client, &gateway, first_key.clone());
        let first_logical_id = network_client
            .opened_session(&first_key)
            .expect("first opened session should exist")
            .logical_session_id;
        let second_session = insert_opened(&mut network_client, &gateway, second_key.clone());
        network_client.push_event(NetworkClientEvent::SessionTerminal {
            logical_session_id: first_logical_id,
            error: NetworkClientError::UnauthorizedDisk {
                disk_id: first_key.remote_disk_id.clone(),
            },
        });
        let network_client_mutex = Mutex::new(network_client);
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(build_runtime(
            "disk-1",
            server_url.as_str(),
            &first_key.remote_disk_id,
        ));
        runtime_store.insert_runtime(build_runtime(
            "disk-2",
            server_url.as_str(),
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
        let backend = SessionSlot::default();
        let gateway = start_gateway(TEST_DISK_ID, TEST_CLAIM_CODE, sample_metadata());
        let server_url = gateway.server_url().to_string();
        let mut network_client = NetworkClientState::default();
        let opened = open_test_session(&mut network_client, &gateway, false);
        let session_handle = opened.session.clone();
        let logical_session_id = opened.logical_session_id;
        let mut draft = NetworkCreateDraft::new("draft-1".to_string(), server_url.clone());
        draft.insert_item(NetworkDraftItem {
            logical_session_id,
            key: NetworkDiskKey::new(server_url.as_str(), TEST_DISK_ID),
            disk_name: "draft-disk".to_string(),
            auth_material: "claim".to_string(),
            session: opened.session,
            metadata: sample_metadata(),
            compact: opened.compact,
        });
        network_client.insert_draft(draft);
        network_client.push_event(NetworkClientEvent::SessionTerminal {
            logical_session_id,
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
        assert!(session_handle.ensure_usable().is_err());
    }

    #[test]
    fn unmounted_runtime_without_opened_session_is_reconciled_to_invalid() {
        let backend = SessionSlot::default();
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
        let backend = SessionSlot::default();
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
        let backend = SessionSlot::default();
        let gateway = start_default_gateway("ABCDEFGHIJKLMNOP", 4096, false);
        let server_url = gateway.server_url().to_string();
        let remote_disk_id = gateway.disk_id().to_string();
        let key = NetworkDiskKey::new(server_url.as_str(), remote_disk_id.as_str());
        let mut network_client = NetworkClientState::default();
        let session = insert_opened(&mut network_client, &gateway, key.clone());
        session.close().expect("session should close");
        let network_client_mutex = Mutex::new(network_client);
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(build_runtime(
            "disk-1",
            server_url.as_str(),
            remote_disk_id.as_str(),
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
            DiskRuntimeStatus::Invalid { .. }
        ));
        let network_client = network_client_mutex
            .lock()
            .expect("network client mutex should not be poisoned");
        assert!(network_client.opened_session(&key).is_none());
    }

    #[test]
    fn data_changed_events_notify_the_matching_mounted_target_once() {
        let backend = SessionSlot::default();
        let gateway = start_default_gateway("ABCDEFGHIJKLMNOP", 4096, false);
        let server_url = gateway.server_url().to_string();
        let remote_disk_id = gateway.disk_id().to_string();
        let key = NetworkDiskKey::new(server_url.as_str(), remote_disk_id.as_str());
        let mut network_client = NetworkClientState::default();
        let session = insert_opened(&mut network_client, &gateway, key);
        let logical_session_id = network_client
            .opened_session(&NetworkDiskKey::new(
                server_url.as_str(),
                remote_disk_id.as_str(),
            ))
            .expect("opened session should exist")
            .logical_session_id;
        for _ in 0..2 {
            network_client
                .push_event(NetworkClientEvent::SessionDataChanged { logical_session_id });
        }
        let network_client_mutex = Mutex::new(network_client);
        let mut runtime_store = DiskRuntimeStore::default();
        let mut runtime = build_runtime("disk-1", server_url.as_str(), remote_disk_id.as_str());
        runtime.set_mounted(71);
        runtime_store.insert_runtime(runtime);
        assert!(!sync_pending_events_with_notify(
            &backend,
            &mut runtime_store,
            &network_client_mutex,
            |_| false
        ));
        let mut notified = Vec::new();

        assert!(!sync_pending_events_with_notify(
            &backend,
            &mut runtime_store,
            &network_client_mutex,
            |device_id| {
                notified.push(device_id);
                true
            },
        ));

        assert_eq!(notified, vec![71]);
        session.close().expect("session should close");
    }
}
