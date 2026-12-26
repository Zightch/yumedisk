//! Draft submission and disposal tests.

use super::*;

use super::super::DisposeNetworkDraftRequest;
use super::super::SubmitNetworkDraftRequest;
use super::super::draft::dispose_network_draft;
use crate::network::test_support::claim_code_for_disk;
use crate::network::test_support::open_test_session;
use crate::network::test_support::start_gateway;
use crate::state::client_config;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkCreateDraft;
use crate::state::network_client::NetworkDiskKey;
use crate::state::network_client::NetworkDraftItem;
use crate::state::network_client::OpenedNetworkDiskSession;
use host_runtime::session::SessionSlot;
use network_core::SessionLifecycleState;
use std::sync::Mutex;

#[test]
fn submit_network_draft_moves_items_to_opened_sessions_and_persists_runtime() {
    with_test_home("submit-success", |_| {
        let backend = SessionSlot::default();
        let mut runtime_store = DiskRuntimeStore::default();
        let gateway = start_gateway(TEST_DISK_ID, TEST_CLAIM_CODE, sample_metadata());
        let server_url = gateway.server_url().to_string();
        let mut network_client = NetworkClientState::default();
        let opened = open_test_session(&mut network_client, &gateway, false);
        let logical_session_id = opened.logical_session_id;
        let mut draft = NetworkCreateDraft::new("draft-1".to_string(), server_url.clone());
        draft.insert_item(NetworkDraftItem {
            logical_session_id,
            key: NetworkDiskKey::new(server_url.as_str(), TEST_DISK_ID),
            disk_name: "network-disk".to_string(),
            auth_material: TEST_CLAIM_CODE.to_string(),
            session: opened.session,
            metadata: sample_metadata(),
            compact: opened.compact,
        });
        let key = NetworkDiskKey::new(server_url.as_str(), TEST_DISK_ID);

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
        assert_eq!(runtime.server_url(), Some(server_url.as_str()));
        assert_eq!(runtime.remote_disk_id(), Some(TEST_DISK_ID));
        assert_eq!(runtime.auth_material(), Some(TEST_CLAIM_CODE));
        assert_eq!(runtime.capacity_bytes(), 4096);

        let network_client = network_client_mutex
            .lock()
            .expect("network client mutex should not be poisoned");
        assert!(network_client.draft("draft-1").is_none());
        let opened = network_client
            .opened_session(&key)
            .expect("formal session should be registered");
        assert_eq!(opened.logical_session_id, logical_session_id);
        assert_eq!(opened.session.session_id(), logical_session_id.get());

        let persisted = client_config::load_client_config()
            .expect("persisted client config should be readable");
        assert_eq!(persisted.disks.len(), 1);
        assert_eq!(persisted.disks[0].local_disk_id, "disk-1");
        assert_eq!(persisted.disks[0].disk_name, "network-disk");
    });
}

#[test]
fn submit_network_draft_does_not_disturb_existing_mounted_runtime() {
    with_test_home("submit-keeps-mounted", |_| {
        let backend = SessionSlot::default();
        let existing_disk_id = "Z9y8X7w6V5u4T3s2";
        let existing_gateway = start_gateway(
            existing_disk_id,
            &claim_code_for_disk(existing_disk_id),
            sample_metadata(),
        );
        let draft_gateway = start_gateway(TEST_DISK_ID, TEST_CLAIM_CODE, sample_metadata());
        let existing_server_url = existing_gateway.server_url().to_string();
        let draft_server_url = draft_gateway.server_url().to_string();
        let existing_key = NetworkDiskKey::new(existing_server_url.as_str(), existing_disk_id);

        let mut runtime_store = DiskRuntimeStore::default();
        let mut existing_runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "mounted-disk".to_string(),
            false,
            existing_server_url.clone(),
            existing_disk_id.to_string(),
            "claim-mounted".to_string(),
            1,
            false,
            false,
            false,
            true,
        );
        existing_runtime.set_mounted(7);
        runtime_store.insert_runtime(existing_runtime);

        let mut network_client = NetworkClientState::default();
        let existing = open_test_session(&mut network_client, &existing_gateway, false);
        network_client.insert_opened_session(OpenedNetworkDiskSession {
            logical_session_id: existing.logical_session_id,
            key: existing_key.clone(),
            session: existing.session,
            metadata: existing.metadata,
            compact: existing.compact,
        });
        let draft_opened = open_test_session(&mut network_client, &draft_gateway, false);
        let mut draft = NetworkCreateDraft::new("draft-1".to_string(), draft_server_url.clone());
        draft.insert_item(NetworkDraftItem {
            logical_session_id: draft_opened.logical_session_id,
            key: NetworkDiskKey::new(draft_server_url.as_str(), TEST_DISK_ID),
            disk_name: "new-network-disk".to_string(),
            auth_material: TEST_CLAIM_CODE.to_string(),
            session: draft_opened.session,
            metadata: draft_opened.metadata,
            compact: draft_opened.compact,
        });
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
    });
}

#[test]
fn submit_network_draft_rejects_duplicate_runtime_and_keeps_draft() {
    let backend = SessionSlot::default();
    let gateway = start_gateway(TEST_DISK_ID, TEST_CLAIM_CODE, sample_metadata());
    let server_url = gateway.server_url().to_string();
    let mut runtime_store = DiskRuntimeStore::default();
    runtime_store.insert_runtime(DiskRuntime::new_network(
        "disk-1".to_string(),
        "existing-disk".to_string(),
        false,
        server_url.clone(),
        TEST_DISK_ID.to_string(),
        "claim-existing".to_string(),
        4096,
        false,
        false,
        false,
        false,
    ));

    let mut network_client = NetworkClientState::default();
    let opened = open_test_session(&mut network_client, &gateway, false);
    let mut draft = NetworkCreateDraft::new("draft-1".to_string(), server_url.clone());
    draft.insert_item(NetworkDraftItem {
        logical_session_id: opened.logical_session_id,
        key: NetworkDiskKey::new(server_url.as_str(), TEST_DISK_ID),
        disk_name: "network-disk".to_string(),
        auth_material: TEST_CLAIM_CODE.to_string(),
        session: opened.session,
        metadata: sample_metadata(),
        compact: opened.compact,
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
    .expect_err("duplicate runtime should reject submit");

    assert_eq!(error.code, "network-disk-duplicate");
    assert_eq!(runtime_store.snapshots().len(), 1);

    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    assert!(network_client.draft("draft-1").is_some());
    assert!(
        network_client
            .opened_session(&NetworkDiskKey::new(server_url.as_str(), TEST_DISK_ID))
            .is_none()
    );
}

#[test]
fn submit_network_draft_rejects_backend_conflict_and_keeps_draft() {
    let backend = SessionSlot::default();
    let mut runtime_store = DiskRuntimeStore::default();
    let gateway = start_gateway(
        TEST_DISK_ID,
        TEST_CLAIM_CODE,
        sample_metadata_with_backend([4; 16]),
    );
    let server_url = gateway.server_url().to_string();
    let mut network_client = NetworkClientState::default();
    let draft_opened = open_test_session(&mut network_client, &gateway, false);
    let live = open_test_session(&mut network_client, &gateway, false);

    let mut draft = NetworkCreateDraft::new("draft-1".to_string(), server_url.clone());
    draft.insert_item(NetworkDraftItem {
        logical_session_id: draft_opened.logical_session_id,
        key: NetworkDiskKey::new(server_url.as_str(), "draft-ro"),
        disk_name: "draft-disk".to_string(),
        auth_material: TEST_CLAIM_CODE.to_string(),
        session: draft_opened.session,
        metadata: draft_opened.metadata,
        compact: draft_opened.compact,
    });

    network_client.insert_opened_session(OpenedNetworkDiskSession {
        logical_session_id: live.logical_session_id,
        key: NetworkDiskKey::new(server_url.as_str(), "live-ro"),
        session: live.session,
        metadata: live.metadata,
        compact: live.compact,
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
            .opened_session(&NetworkDiskKey::new(server_url.as_str(), "live-ro"))
            .is_some()
    );
}

#[test]
fn dispose_network_draft_removes_draft_and_closes_item_sessions() {
    let gateway = start_gateway(TEST_DISK_ID, TEST_CLAIM_CODE, sample_metadata());
    let server_url = gateway.server_url().to_string();
    let mut network_client = NetworkClientState::default();
    let opened = open_test_session(&mut network_client, &gateway, false);
    let session_handle = opened.session.clone();
    let mut draft = NetworkCreateDraft::new("draft-1".to_string(), server_url.clone());
    draft.insert_item(NetworkDraftItem {
        logical_session_id: opened.logical_session_id,
        key: NetworkDiskKey::new(server_url.as_str(), TEST_DISK_ID),
        disk_name: "network-disk".to_string(),
        auth_material: TEST_CLAIM_CODE.to_string(),
        session: opened.session,
        metadata: sample_metadata(),
        compact: opened.compact,
    });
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
        let backend = SessionSlot::default();
        let mut runtime_store = DiskRuntimeStore::default();
        let gateway = start_gateway(TEST_DISK_ID, TEST_CLAIM_CODE, sample_metadata());
        let server_url = gateway.server_url().to_string();
        let mut network_client = NetworkClientState::default();
        let opened = open_test_session(&mut network_client, &gateway, false);
        let old_logical_session_id = opened.logical_session_id;
        opened.session.close().expect("draft session should close");

        let mut draft = NetworkCreateDraft::new("draft-1".to_string(), server_url.clone());
        draft.insert_item(NetworkDraftItem {
            logical_session_id: old_logical_session_id,
            key: NetworkDiskKey::new(server_url.as_str(), TEST_DISK_ID),
            disk_name: "recovered-disk".to_string(),
            auth_material: TEST_CLAIM_CODE.to_string(),
            session: opened.session,
            metadata: sample_metadata(),
            compact: opened.compact,
        });

        network_client.insert_draft(draft);
        let network_client_mutex = Mutex::new(network_client);

        // 在重建成功、持久化之前让提交失败。下一次提交必须可以重新取得草稿。
        let denied = submit_with(
            &network_client_mutex,
            SubmitNetworkDraftRequest {
                draft_id: "draft-1".to_owned(),
            },
            |_| {
                let state = network_client_mutex
                    .try_lock()
                    .expect("no network lock during commit");
                assert!(state.draft("draft-1").unwrap().is_submitting());
                Err(crate::api_error::ApiError::new(
                    "test-abort",
                    "中断提交",
                    None,
                ))
            },
        );
        assert_eq!(denied.unwrap_err().code, "test-abort");
        assert!(
            !network_client_mutex
                .lock()
                .unwrap()
                .draft("draft-1")
                .unwrap()
                .is_submitting()
        );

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
            .opened_session(&NetworkDiskKey::new(server_url.as_str(), TEST_DISK_ID))
            .expect("rebuilt session should become formal");
        assert_ne!(opened.logical_session_id, old_logical_session_id);
        assert!(!matches!(
            opened.session.status().lifecycle,
            SessionLifecycleState::Closed | SessionLifecycleState::Terminal
        ));
        assert!(network_client.draft("draft-1").is_none());
    });
}
