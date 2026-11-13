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
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkCreateDraft;
use crate::state::network_client::NetworkDiskKey;
use crate::state::network_client::NetworkDraftItem;
use network_core::client::DiskSession;
use network_core::client::LogicalSessionId;
use network_core::protocol::ClientOperationCode;
use network_core::protocol::FLAG_NOTICE;
use network_core::protocol::FLAG_RESPONSE;
use network_core::protocol::HEADER_SIZE;
use network_core::protocol::PROTOCOL_VERSION;
use network_core::protocol::ProtocolClientError;
use network_core::protocol::ProtocolHeader;
use network_core::protocol::ProtocolStatusCode;
use network_core::protocol::SESSION_CLOSE_REASON_NORMAL_CLOSE;
use network_core::protocol::SessionCloseNotice;
use network_core::protocol::parse_header;
use network_core::protocol::parse_request_header;
use network_core::test_support::expect_client_hello;
use network_core::test_support::stage_connection;
use network_core::transport::MAX_FRAME_PAYLOAD_BYTES;
use network_core::transport::read_frame_into;
use network_core::transport::write_frame;
use std::net::TcpListener;
use std::sync::Mutex;
use std::thread;
#[test]
fn add_network_draft_item_rejects_duplicate_remote_before_handshake() {
    let server_url = "zydn://127.0.0.1:9017";
    let (draft, _) = build_draft_with_item("draft-1", server_url, "A1b2C3d4E5f6G7h8", 42);
    let mut network_client = NetworkClientState::default();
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
}

#[test]
fn prepared_add_is_rechecked_after_a_competing_import_commits() {
    let server_url = "zydn://127.0.0.1:9016";
    let remote_disk_id = "A1b2C3d4E5f6G7h8";
    let mut network_client = NetworkClientState::default();
    network_client.insert_draft(NetworkCreateDraft::new(
        "draft-1".to_string(),
        server_url.to_string(),
    ));
    let network_client_mutex = Mutex::new(network_client);
    let prepared = PreparedNetworkDraftItem {
        draft_id: "draft-1".to_string(),
        server_url: server_url.to_string(),
        item: NetworkDraftItem {
            logical_session_id: network_core::client::LogicalSessionId::new(81),
            key: NetworkDiskKey::new(server_url, remote_disk_id),
            disk_name: "draft-disk".to_string(),
            auth_material: "claim".to_string(),
            session: DiskSession::new(
                stage_connection(server_url, 81),
                81,
                default_runtime_config_handle(),
            )
            .expect("prepared session should build"),
            metadata: sample_metadata(),
        },
    };

    let mut runtime_store = DiskRuntimeStore::default();
    runtime_store.insert_runtime(DiskRuntime::new_network(
        "disk-1".to_string(),
        "imported-disk".to_string(),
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
    ));

    let error = commit_prepared_network_draft_item(&runtime_store, &network_client_mutex, prepared)
        .expect_err("competing import should win the unique key");

    assert_eq!(error.code, "network-disk-duplicate");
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
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener
        .local_addr()
        .expect("server addr should exist")
        .to_string();
    let server_url = format!("zydn://{address}");
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        let auth_start = read_frame_into(&mut stream, &mut buffer)
            .expect("auth start should be readable")
            .to_vec();
        let auth_start_header =
            parse_request_header(&auth_start).expect("auth start header should parse");
        assert_eq!(auth_start_header.op_code, ClientOperationCode::AuthStart);

        let mut auth_start_body = Vec::new();
        auth_start_body.push(1);
        auth_start_body.extend_from_slice(&30u16.to_be_bytes());
        auth_start_body.extend_from_slice(&[5u8; 16]);
        auth_start_body.extend_from_slice(&3u16.to_be_bytes());
        auth_start_body.extend_from_slice(b"tok");
        let auth_start_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::AuthStart,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: auth_start_header.request_id,
            session_id: 0,
        }
        .encode(&auth_start_body);
        write_frame(&mut stream, &auth_start_response)
            .expect("auth start response should be writable");

        let auth_finish = read_frame_into(&mut stream, &mut buffer)
            .expect("auth finish should be readable")
            .to_vec();
        let auth_finish_header =
            parse_request_header(&auth_finish).expect("auth finish header should parse");
        assert_eq!(auth_finish_header.op_code, ClientOperationCode::AuthFinish);

        let auth_finish_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::AuthFinish,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: auth_finish_header.request_id,
            session_id: 0,
        }
        .encode(&88u64.to_be_bytes());
        write_frame(&mut stream, &auth_finish_response)
            .expect("auth finish response should be writable");

        let session_open = read_frame_into(&mut stream, &mut buffer)
            .expect("session open should be readable")
            .to_vec();
        let session_open_header =
            parse_request_header(&session_open).expect("session open header should parse");
        assert_eq!(
            session_open_header.op_code,
            ClientOperationCode::SessionOpen
        );

        let session_open_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::SessionOpen,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: session_open_header.request_id,
            session_id: 77,
        }
        .encode(&[]);
        write_frame(&mut stream, &session_open_response)
            .expect("session open response should be writable");

        let renegotiate = read_frame_into(&mut stream, &mut buffer)
            .expect("renegotiate should be readable")
            .to_vec();
        let renegotiate_header =
            parse_request_header(&renegotiate).expect("renegotiate header should parse");
        assert_eq!(
            renegotiate_header.op_code,
            ClientOperationCode::CompactRenegotiate
        );
        let mut renegotiate_body = Vec::new();
        renegotiate_body.extend_from_slice(&0u16.to_be_bytes());
        renegotiate_body.push(1);
        renegotiate_body.push(0);
        renegotiate_body.extend_from_slice(&0u16.to_be_bytes());
        let renegotiate_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::CompactRenegotiate,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: renegotiate_header.request_id,
            session_id: 77,
        }
        .encode(&renegotiate_body);
        write_frame(&mut stream, &renegotiate_response)
            .expect("renegotiate response should be writable");

        let resume = read_frame_into(&mut stream, &mut buffer)
            .expect("resume should be readable")
            .to_vec();
        let resume_header = parse_request_header(&resume).expect("resume header should parse");
        assert_eq!(resume_header.op_code, ClientOperationCode::SessionResume);
        let resume_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::SessionResume,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: resume_header.request_id,
            session_id: 77,
        }
        .encode(&[]);
        write_frame(&mut stream, &resume_response).expect("resume response should be writable");

        let session_describe = read_frame_into(&mut stream, &mut buffer)
            .expect("session describe should be readable")
            .to_vec();
        let session_describe_header =
            parse_request_header(&session_describe).expect("describe header should parse");
        assert_eq!(
            session_describe_header.op_code,
            ClientOperationCode::SessionDescribe
        );
        assert_eq!(session_describe_header.session_id, 77);

        let mut describe_body = Vec::new();
        describe_body.extend_from_slice(&4096u64.to_be_bytes());
        describe_body.extend_from_slice(&0u16.to_be_bytes());
        describe_body.extend_from_slice(&0u16.to_be_bytes());
        describe_body.extend_from_slice(&[9u8; 16]);
        let session_describe_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::SessionDescribe,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: session_describe_header.request_id,
            session_id: 77,
        }
        .encode(&describe_body);
        write_frame(&mut stream, &session_describe_response)
            .expect("describe response should be writable");

        let session_close = read_frame_into(&mut stream, &mut buffer)
            .expect("session close notice should be readable")
            .to_vec();
        let session_close_header =
            parse_header(&session_close).expect("session close header should parse");
        assert_eq!(session_close_header.flags, FLAG_NOTICE);
        assert_eq!(
            session_close_header.op_code,
            ClientOperationCode::SessionCloseNotice
        );
        let close_notice =
            SessionCloseNotice::decode_notice(&session_close).expect("close notice decode");
        assert_eq!(close_notice.session_id, 77);
        assert_eq!(close_notice.reason_code, SESSION_CLOSE_REASON_NORMAL_CLOSE);
    });

    let runtime_store = DiskRuntimeStore::default();
    let mut network_client = NetworkClientState::default();
    let existing_connection = stage_connection(&server_url, 13);
    let existing_session =
        DiskSession::new(existing_connection, 13, default_runtime_config_handle())
            .expect("existing session should build");
    network_client.insert_opened_session(crate::state::network_client::OpenedNetworkDiskSession {
        logical_session_id: network_core::client::LogicalSessionId::new(13),
        key: NetworkDiskKey::new(&server_url, "existing-ro"),
        session: existing_session,
        metadata: sample_metadata_with_backend([9; 16]),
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
            claim_code:
                "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab"
                    .to_string(),
        },
    )
    .expect_err("backend conflict should reject add");

    assert_eq!(error.code, "network-backend-conflict");
    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    let draft = network_client
        .draft(&draft.draft_id)
        .expect("draft should remain after rejection");
    assert!(draft.items.is_empty());
    assert!(
        network_client
            .opened_session(&NetworkDiskKey::new(&server_url, "existing-ro"))
            .is_some()
    );

    server.join().expect("server should join");
}

#[test]
fn collect_network_draft_item_errors_returns_every_conflicting_item_by_id() {
    let server_url = "zydn://127.0.0.1:9017";
    let first_connection = stage_connection(server_url, 71);
    let second_connection = stage_connection(server_url, 72);
    let first_session = DiskSession::new(first_connection, 71, default_runtime_config_handle())
        .expect("first session should build");
    let second_session = DiskSession::new(second_connection, 72, default_runtime_config_handle())
        .expect("second session should build");

    let mut draft = NetworkCreateDraft::new("draft-1".to_string(), server_url.to_string());
    draft.insert_item(NetworkDraftItem {
        logical_session_id: LogicalSessionId::new(71),
        key: NetworkDiskKey::new(server_url, "disk-a"),
        disk_name: "disk-a".to_string(),
        auth_material: TEST_CLAIM_CODE.to_string(),
        session: first_session,
        metadata: sample_metadata_with_backend([7; 16]),
    });
    draft.insert_item(NetworkDraftItem {
        logical_session_id: LogicalSessionId::new(72),
        key: NetworkDiskKey::new(server_url, "disk-b"),
        disk_name: "disk-b".to_string(),
        auth_material: TEST_CLAIM_CODE.to_string(),
        session: second_session,
        metadata: sample_metadata_with_backend([7; 16]),
    });

    let mut network_client = NetworkClientState::default();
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
    let snapshot = map_network_error_snapshot(&network_core::client::NetworkClientError::Protocol(
        ProtocolClientError::InvalidBody("session_describe_reserved"),
    ));

    assert_eq!(snapshot.code, "network-protocol-failed");
    assert_eq!(snapshot.message, "协议处理失败");
    assert!(!is_connection_error_code(&snapshot.code));
}
