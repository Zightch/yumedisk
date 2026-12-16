//! Draft submission and disposal tests.

use super::*;

use super::super::DisposeNetworkDraftRequest;
use super::super::SubmitNetworkDraftRequest;
use super::super::draft::dispose_network_draft;
use crate::state::client_config;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkCreateDraft;
use crate::state::network_client::NetworkDiskKey;
use crate::state::network_client::NetworkDraftItem;
use backend_rust::BackendContext;
use network_core::client::DiskSession;
use network_core::client::LogicalSessionId;
use network_core::test_support::stage_connection;
use std::sync::Mutex;
#[test]
fn submit_network_draft_moves_items_to_opened_sessions_and_persists_runtime() {
    with_test_home("submit-success", |_| {
        let backend = BackendContext::default();
        let mut runtime_store = DiskRuntimeStore::default();
        let harness = ConnectedSessionHarness::new(31);
        let mut draft = NetworkCreateDraft::new("draft-1".to_string(), harness.server_url.clone());
        draft.insert_item(NetworkDraftItem {
            logical_session_id: network_core::client::LogicalSessionId::new(31),
            key: NetworkDiskKey::new(&harness.server_url, "A1b2C3d4E5f6G7h8"),
            disk_name: "network-disk".to_string(),
            auth_material: TEST_CLAIM_CODE.to_string(),
            session: harness.session(31),
            metadata: sample_metadata(),
        });
        let key = NetworkDiskKey::new(&harness.server_url, "A1b2C3d4E5f6G7h8");

        let mut network_client = NetworkClientState::default();
        network_client.insert_draft(draft);
        let network_client_mutex = Mutex::new(network_client);

        submit_network_draft_for_test(
            &backend,
            &mut runtime_store,
            &network_client_mutex,
            SubmitNetworkDraftRequest {
                draft_id: "draft-1".to_string(),
            },
        )
        .expect("submit should succeed");

        let runtime = runtime_store
            .find_runtime("disk-1")
            .expect("runtime should be inserted");
        assert_eq!(runtime.status(), &DiskRuntimeStatus::Unmounted);
        assert_eq!(runtime.server_url(), Some(harness.server_url.as_str()));
        assert_eq!(runtime.remote_disk_id(), Some("A1b2C3d4E5f6G7h8"));
        assert_eq!(runtime.auth_material(), Some(TEST_CLAIM_CODE));
        assert_eq!(runtime.capacity_bytes(), 4096);

        let network_client = network_client_mutex
            .lock()
            .expect("network client mutex should not be poisoned");
        assert!(network_client.draft("draft-1").is_none());
        let opened = network_client
            .opened_session(&key)
            .expect("formal session should be registered");
        assert_eq!(opened.logical_session_id, LogicalSessionId::new(31));
        assert_eq!(opened.session.session_id(), 31);

        let persisted = client_config::load_client_config()
            .expect("persisted client config should be readable");
        assert_eq!(persisted.disks.len(), 1);
        assert_eq!(persisted.disks[0].local_disk_id, "disk-1");
        assert_eq!(persisted.disks[0].disk_name, "network-disk");

        harness.shutdown();
    });
}

#[test]
fn submit_network_draft_does_not_disturb_existing_mounted_runtime() {
    with_test_home("submit-keeps-mounted", |_| {
        let backend = BackendContext::default();
        let existing_harness = ConnectedSessionHarness::new(33);
        let draft_harness = ConnectedSessionHarness::new(34);
        let existing_key = NetworkDiskKey::new(&existing_harness.server_url, "Z9y8X7w6V5u4T3s2");

        let mut runtime_store = DiskRuntimeStore::default();
        let mut existing_runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "mounted-disk".to_string(),
            false,
            existing_harness.server_url.clone(),
            "Z9y8X7w6V5u4T3s2".to_string(),
            "claim-mounted".to_string(),
            1,
            false,
            false,
            false,
            0,
            true,
        );
        existing_runtime.set_mounted(7);
        runtime_store.insert_runtime(existing_runtime);

        let mut draft =
            NetworkCreateDraft::new("draft-1".to_string(), draft_harness.server_url.clone());
        draft.insert_item(NetworkDraftItem {
            logical_session_id: network_core::client::LogicalSessionId::new(34),
            key: NetworkDiskKey::new(&draft_harness.server_url, "A1b2C3d4E5f6G7h8"),
            disk_name: "new-network-disk".to_string(),
            auth_material: TEST_CLAIM_CODE.to_string(),
            session: draft_harness.session(34),
            metadata: sample_metadata(),
        });

        let mut network_client = NetworkClientState::default();
        network_client.insert_opened_session(
            crate::state::network_client::OpenedNetworkDiskSession {
                logical_session_id: network_core::client::LogicalSessionId::new(33),
                key: existing_key.clone(),
                session: existing_harness.session(33),
                metadata: sample_metadata(),
            },
        );
        network_client.insert_draft(draft);
        let network_client_mutex = Mutex::new(network_client);

        submit_network_draft_for_test(
            &backend,
            &mut runtime_store,
            &network_client_mutex,
            SubmitNetworkDraftRequest {
                draft_id: "draft-1".to_string(),
            },
        )
        .expect("submit should succeed");

        let existing_runtime = runtime_store
            .find_runtime("disk-1")
            .expect("mounted runtime should exist");
        assert_eq!(
            existing_runtime.status(),
            &DiskRuntimeStatus::Mounted { device_id: 7 }
        );
        assert_eq!(existing_runtime.capacity_bytes(), 1);
        assert!(existing_runtime.source_read_only());
        assert!(!existing_runtime.configured_read_only());

        let new_runtime = runtime_store
            .find_runtime("disk-2")
            .expect("new runtime should be inserted");
        assert_eq!(new_runtime.status(), &DiskRuntimeStatus::Unmounted);

        existing_harness.shutdown();
        draft_harness.shutdown();
    });
}

#[test]
fn submit_network_draft_rejects_duplicate_runtime_and_keeps_draft() {
    let backend = BackendContext::default();
    let mut runtime_store = DiskRuntimeStore::default();
    runtime_store.insert_runtime(DiskRuntime::new_network(
        "disk-1".to_string(),
        "existing-disk".to_string(),
        false,
        "zydn://127.0.0.1:9011".to_string(),
        "Z9y8X7w6V5u4T3s2".to_string(),
        "claim-existing".to_string(),
        4096,
        false,
        false,
        false,
        0,
        false,
    ));

    let (draft, _) =
        build_draft_with_item("draft-1", "zydn://127.0.0.1:9011", "Z9y8X7w6V5u4T3s2", 41);
    let mut network_client = NetworkClientState::default();
    network_client.insert_draft(draft);
    let network_client_mutex = Mutex::new(network_client);

    let error = submit_network_draft_for_test(
        &backend,
        &mut runtime_store,
        &network_client_mutex,
        SubmitNetworkDraftRequest {
            draft_id: "draft-1".to_string(),
        },
    )
    .expect_err("duplicate runtime should reject submit");

    assert_eq!(error.code, "network-disk-duplicate");
    assert_eq!(runtime_store.snapshots().len(), 1);

    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    assert!(network_client.draft("draft-1").is_some());
    assert!(
        network_client
            .opened_session(&NetworkDiskKey::new(
                "zydn://127.0.0.1:9011",
                "Z9y8X7w6V5u4T3s2",
            ))
            .is_none()
    );
}

#[test]
fn submit_network_draft_rejects_backend_conflict_and_keeps_draft() {
    let backend = BackendContext::default();
    let mut runtime_store = DiskRuntimeStore::default();
    let harness = ConnectedSessionHarness::new(61);
    let live_connection = stage_connection(&harness.server_url, 62);
    let live_session = DiskSession::new(live_connection, 62, default_runtime_config_handle())
        .expect("live session should build");

    let mut draft = NetworkCreateDraft::new("draft-1".to_string(), harness.server_url.clone());
    draft.insert_item(NetworkDraftItem {
        logical_session_id: network_core::client::LogicalSessionId::new(61),
        key: NetworkDiskKey::new(&harness.server_url, "draft-ro"),
        disk_name: "draft-disk".to_string(),
        auth_material: "claim-draft".to_string(),
        session: harness.session(61),
        metadata: sample_metadata_with_backend([4; 16]),
    });

    let mut network_client = NetworkClientState::default();
    network_client.insert_opened_session(crate::state::network_client::OpenedNetworkDiskSession {
        logical_session_id: network_core::client::LogicalSessionId::new(62),
        key: NetworkDiskKey::new(&harness.server_url, "live-ro"),
        session: live_session,
        metadata: sample_metadata_with_backend([4; 16]),
    });
    network_client.insert_draft(draft);
    let network_client_mutex = Mutex::new(network_client);

    let error = submit_network_draft_for_test(
        &backend,
        &mut runtime_store,
        &network_client_mutex,
        SubmitNetworkDraftRequest {
            draft_id: "draft-1".to_string(),
        },
    )
    .expect_err("backend conflict should reject submit");

    assert_eq!(error.code, "network-backend-conflict");
    assert!(runtime_store.snapshots().is_empty());

    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    assert!(network_client.draft("draft-1").is_some());
    assert!(
        network_client
            .opened_session(&NetworkDiskKey::new(&harness.server_url, "live-ro"))
            .is_some()
    );

    harness.shutdown();
}

#[test]
fn dispose_network_draft_removes_draft_and_closes_item_sessions() {
    let (draft, session_handle) =
        build_draft_with_item("draft-1", "zydn://127.0.0.1:9012", "Q1w2E3r4T5y6U7i8", 51);
    let mut network_client = NetworkClientState::default();
    network_client.insert_draft(draft);
    let network_client_mutex = Mutex::new(network_client);

    dispose_network_draft(
        &network_client_mutex,
        DisposeNetworkDraftRequest {
            draft_id: "draft-1".to_string(),
        },
    )
    .expect("dispose should succeed");

    assert!(session_handle.ensure_usable().is_err());

    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    assert!(network_client.draft("draft-1").is_none());
}

#[test]
fn submit_rebuilds_a_terminal_draft_session_from_its_saved_claim_code() {
    with_test_home("submit-rebuilds-terminal", |_| {
        let backend = BackendContext::default();
        let mut runtime_store = DiskRuntimeStore::default();
        let harness = ConnectedSessionHarness::new(73);
        let session = harness.session(73);
        session.close().expect("draft session should close");

        let mut draft = NetworkCreateDraft::new("draft-1".to_string(), harness.server_url.clone());
        draft.insert_item(NetworkDraftItem {
            logical_session_id: LogicalSessionId::new(73),
            key: NetworkDiskKey::new(&harness.server_url, "A1b2C3d4E5f6G7h8"),
            disk_name: "recovered-disk".to_string(),
            auth_material: TEST_CLAIM_CODE.to_string(),
            session,
            metadata: sample_metadata(),
        });

        let mut network_client = NetworkClientState::default();
        network_client.insert_draft(draft);
        let network_client_mutex = Mutex::new(network_client);

        submit_network_draft_for_test(
            &backend,
            &mut runtime_store,
            &network_client_mutex,
            SubmitNetworkDraftRequest {
                draft_id: "draft-1".to_string(),
            },
        )
        .expect("terminal draft should be rebuilt and submitted");

        let network_client = network_client_mutex
            .lock()
            .expect("network client mutex should not be poisoned");
        let opened = network_client
            .opened_session(&NetworkDiskKey::new(
                &harness.server_url,
                "A1b2C3d4E5f6G7h8",
            ))
            .expect("rebuilt session should become formal");
        assert_ne!(opened.logical_session_id, LogicalSessionId::new(73));
        assert!(!opened.session.is_closed());
        assert!(network_client.draft("draft-1").is_none());
        drop(network_client);
        harness.shutdown();
    });
}
