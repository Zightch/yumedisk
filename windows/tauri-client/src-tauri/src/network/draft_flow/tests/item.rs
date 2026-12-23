//! Draft item tests.

use super::*;

use super::super::AddNetworkDraftItemRequest;
use super::super::CreateNetworkDraftRequest;
use super::super::PreparedNetworkDraftItem;
use super::super::draft::create_network_draft;
use super::super::errors::is_connection_error_code;
use super::super::errors::map_network_error_snapshot;
use super::super::item::add_network_draft_item;
use super::super::item::commit_prepared_network_draft_item;
use super::super::item::validate_network_draft_item;
use super::super::submit::collect_network_draft_item_errors;
use crate::network::test_support::open_test_session;
use crate::network::test_support::start_gateway;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkCreateDraft;
use crate::state::network_client::NetworkDiskKey;
use crate::state::network_client::NetworkDraftItem;
use crate::state::network_client::OpenedNetworkDiskSession;
use network_core::NetworkClientError;
use network_core::SessionCloseReason;
use std::sync::Mutex;
use std::thread;
use std::time::Duration;
use std::time::Instant;

#[test]
fn add_network_draft_item_rejects_duplicate_remote_before_handshake() {
    let gateway = start_gateway(TEST_DISK_ID, TEST_CLAIM_CODE, sample_metadata());
    let server_url = gateway.server_url().to_string();
    let mut network_client = NetworkClientState::default();
    let opened = open_test_session(&mut network_client, &gateway, false);
    let mut draft =
        NetworkCreateDraft::new("draft-1".to_string(), server_url.clone());
    draft.insert_item(NetworkDraftItem {
        logical_session_id: opened.logical_session_id,
        key: NetworkDiskKey::new(server_url.as_str(), gateway.disk_id()),
        disk_name: "existing-disk".to_string(),
        auth_material: TEST_CLAIM_CODE.to_string(),
        session: opened.session,
        metadata: sample_metadata(),
        compact: opened.compact,
    });
    network_client.insert_draft(draft);
    let network_client_mutex = Mutex::new(network_client);
    let runtime_store = DiskRuntimeStore::default();

    let error = validate_network_draft_item(
        &runtime_store,
        &network_client_mutex,
        &AddNetworkDraftItemRequest {
            draft_id: "draft-1".to_string(),
            disk_name: "duplicate-disk".to_string(),
            claim_code: TEST_CLAIM_CODE.to_string(),
        },
    )
    .expect_err("duplicate remote disk should fail before network handshake");

    assert_eq!(error.code, "network-disk-duplicate");
    assert_eq!(gateway.open_count(), 1);
}

#[test]
fn prepared_add_is_rechecked_after_a_competing_import_commits() {
    let remote_disk_id = TEST_DISK_ID;
    let gateway = start_gateway(remote_disk_id, TEST_CLAIM_CODE, sample_metadata());
    let server_url = gateway.server_url().to_string();
    let mut network_client = NetworkClientState::default();
    network_client.insert_draft(NetworkCreateDraft::new(
        "draft-1".to_string(),
        server_url.clone(),
    ));
    let opened = open_test_session(&mut network_client, &gateway, false);
    let session_handle = opened.session.clone();
    let network_client_mutex = Mutex::new(network_client);
    let prepared = PreparedNetworkDraftItem {
        draft_id: "draft-1".to_string(),
        server_url: server_url.clone(),
        item: NetworkDraftItem {
            logical_session_id: opened.logical_session_id,
            key: NetworkDiskKey::new(server_url.as_str(), remote_disk_id),
            disk_name: "draft-disk".to_string(),
            auth_material: TEST_CLAIM_CODE.to_string(),
            session: opened.session,
            metadata: sample_metadata(),
            compact: opened.compact,
        },
    };

    let mut runtime_store = DiskRuntimeStore::default();
    runtime_store.insert_runtime(DiskRuntime::new_network(
        "disk-1".to_string(),
        "imported-disk".to_string(),
        false,
        server_url.clone(),
        remote_disk_id.to_string(),
        TEST_CLAIM_CODE.to_string(),
        4096,
        false,
        false,
        false,
        false,
    ));

    let error = commit_prepared_network_draft_item(&runtime_store, &network_client_mutex, prepared)
        .expect_err("competing import should win the unique key");

    assert_eq!(error.code, "network-disk-duplicate");
    assert!(session_handle.ensure_usable().is_err());
    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    assert!(
        network_client
            .draft("draft-1")
            .expect("draft should remain")
            .items
            .is_empty()
    );
}

#[test]
fn add_network_draft_item_rejects_known_backend_conflict_and_closes_session() {
    let gateway = start_gateway(
        TEST_DISK_ID,
        TEST_CLAIM_CODE,
        sample_metadata_with_backend([9; 16]),
    );
    let server_url = gateway.server_url().to_string();
    let runtime_store = DiskRuntimeStore::default();
    let mut network_client = NetworkClientState::default();
    let existing = open_test_session(&mut network_client, &gateway, false);
    network_client.insert_opened_session(OpenedNetworkDiskSession {
        logical_session_id: existing.logical_session_id,
        key: NetworkDiskKey::new(server_url.as_str(), "existing-ro"),
        session: existing.session,
        metadata: existing.metadata,
        compact: existing.compact,
    });
    let network_client_mutex = Mutex::new(network_client);

    let draft = create_network_draft(
        &network_client_mutex,
        CreateNetworkDraftRequest {
            server_url: server_url.clone(),
        },
    )
    .expect("draft creation should succeed");
    let error = add_network_draft_item(
        &runtime_store,
        &network_client_mutex,
        AddNetworkDraftItemRequest {
            draft_id: draft.draft_id.clone(),
            disk_name: "network-disk".to_string(),
            claim_code: TEST_CLAIM_CODE.to_string(),
        },
    )
    .expect_err("backend conflict should reject add");

    assert_eq!(error.code, "network-backend-conflict");
    let deadline = Instant::now() + Duration::from_secs(2);
    while gateway.close_notice_reasons().is_empty() && Instant::now() < deadline {
        thread::sleep(Duration::from_millis(5));
    }
    assert!(gateway.open_count() >= 2);
    assert!(
        gateway
            .close_notice_reasons()
            .iter()
            .any(|(_, reason)| *reason == SessionCloseReason::NormalClose.code())
    );
    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    let draft = network_client
        .draft(&draft.draft_id)
        .expect("draft should remain after rejection");
    assert!(draft.items.is_empty());
    assert!(
        network_client
            .opened_session(&NetworkDiskKey::new(server_url.as_str(), "existing-ro"))
            .is_some()
    );
}

#[test]
fn collect_network_draft_item_errors_returns_every_conflicting_item_by_id() {
    let gateway = start_gateway(
        TEST_DISK_ID,
        TEST_CLAIM_CODE,
        sample_metadata_with_backend([7; 16]),
    );
    let server_url = gateway.server_url().to_string();
    let mut network_client = NetworkClientState::default();
    let first = open_test_session(&mut network_client, &gateway, false);
    let second = open_test_session(&mut network_client, &gateway, false);

    let mut draft = NetworkCreateDraft::new("draft-1".to_string(), server_url.clone());
    draft.insert_item(NetworkDraftItem {
        logical_session_id: first.logical_session_id,
        key: NetworkDiskKey::new(server_url.as_str(), "disk-a"),
        disk_name: "disk-a".to_string(),
        auth_material: TEST_CLAIM_CODE.to_string(),
        session: first.session,
        metadata: first.metadata,
        compact: first.compact,
    });
    draft.insert_item(NetworkDraftItem {
        logical_session_id: second.logical_session_id,
        key: NetworkDiskKey::new(server_url.as_str(), "disk-b"),
        disk_name: "disk-b".to_string(),
        auth_material: TEST_CLAIM_CODE.to_string(),
        session: second.session,
        metadata: second.metadata,
        compact: second.compact,
    });

    network_client.insert_draft(draft);
    let network_client_mutex = Mutex::new(network_client);
    let errors = collect_network_draft_item_errors(
        &DiskRuntimeStore::default(),
        &network_client_mutex,
        "draft-1",
    )
    .expect("draft validation should complete");

    assert_eq!(
        errors
            .iter()
            .map(|item| item.remote_disk_id.as_str())
            .collect::<Vec<_>>(),
        vec!["disk-a", "disk-b"]
    );
    assert!(
        errors
            .iter()
            .all(|item| item.error.code == "network-backend-conflict")
    );
}

#[test]
fn protocol_failure_remains_scoped_to_the_draft_item() {
    let snapshot = map_network_error_snapshot(&NetworkClientError::Protocol(
        "session_describe_reserved".to_string(),
    ));

    assert_eq!(snapshot.code, "network-protocol-failed");
    assert_eq!(snapshot.message, "协议处理失败");
    assert!(!is_connection_error_code(&snapshot.code));
}
