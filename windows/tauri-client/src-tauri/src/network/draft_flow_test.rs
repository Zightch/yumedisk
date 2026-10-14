use std::env;
use std::ffi::OsString;
use std::fs;
use std::net::TcpListener;
use std::net::TcpStream;
use std::path::Path;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::OnceLock;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::thread;
use std::time::Duration;

use backend_rust::BackendContext;
use network_core::client::DiskSession;
use network_core::client::GatewayConnection;
use network_core::client::LogicalSessionId;
use network_core::client::SessionMetadata;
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

use super::AddNetworkDraftItemRequest;
use super::CreateNetworkDraftRequest;
use super::DisposeNetworkDraftRequest;
use super::PreparedNetworkDraftItem;
use super::SubmitNetworkDraftRequest;
use super::add_network_draft_item;
use super::collect_network_draft_item_errors;
use super::commit_prepared_network_draft_item;
use super::commit_prepared_network_draft_submission;
use super::create_network_draft;
use super::dispose_network_draft;
use super::is_connection_error_code;
use super::map_network_error_snapshot;
use super::prepare_network_draft_submission;
use super::validate_network_draft_item;
use super::validate_network_draft_submission;
use crate::state::client_config;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkCreateDraft;
use crate::state::network_client::NetworkDiskKey;
use crate::state::network_client::NetworkDraftItem;

static TEST_HOME_LOCK: OnceLock<Mutex<()>> = OnceLock::new();
const TEST_CLAIM_CODE: &str =
    "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";

struct TestHomeGuard {
    previous_userprofile: Option<OsString>,
    previous_home: Option<OsString>,
    path: PathBuf,
}

struct ConnectedSessionHarness {
    server_url: String,
    connection: Arc<GatewayConnection>,
    stop: Arc<AtomicBool>,
    server: thread::JoinHandle<()>,
}

fn submit_network_draft_for_test(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    request: SubmitNetworkDraftRequest,
) -> Result<(), crate::api_error::ApiError> {
    validate_network_draft_submission(runtime_store, network_client_mutex, &request.draft_id)?;
    let prepared = prepare_network_draft_submission(network_client_mutex, request)?;
    commit_prepared_network_draft_submission(backend, runtime_store, network_client_mutex, prepared)
        .and_then(|result| {
            if result.committed {
                Ok(())
            } else if let Some(item) = result.item_errors.into_iter().next() {
                Err(crate::api_error::ApiError::new(
                    item.error.code,
                    item.error.message,
                    item.error.detail,
                ))
            } else {
                Err(crate::api_error::ApiError::new(
                    "network-session-unavailable",
                    "网络连接或会话已经失效",
                    None,
                ))
            }
        })
}

impl TestHomeGuard {
    fn new(path: PathBuf) -> Self {
        fs::create_dir_all(&path).expect("test home directory should be created");
        let previous_userprofile = env::var_os("USERPROFILE");
        let previous_home = env::var_os("HOME");
        unsafe {
            env::set_var("USERPROFILE", &path);
            env::set_var("HOME", &path);
        }
        Self {
            previous_userprofile,
            previous_home,
            path,
        }
    }
}

impl ConnectedSessionHarness {
    fn new(session_id: u64) -> Self {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        listener
            .set_nonblocking(true)
            .expect("listener should become nonblocking");
        let address = listener
            .local_addr()
            .expect("local addr should exist")
            .to_string();
        let server_url = format!("zydn://{address}");
        let stop = Arc::new(AtomicBool::new(false));
        let stop_for_server = Arc::clone(&stop);
        let server = thread::spawn(move || {
            let mut connections = Vec::new();
            while !stop_for_server.load(Ordering::SeqCst) {
                match listener.accept() {
                    Ok((stream, _)) => {
                        let stop = Arc::clone(&stop_for_server);
                        connections.push(thread::spawn(move || {
                            serve_harness_connection(stream, stop)
                        }));
                    }
                    Err(error) if error.kind() == std::io::ErrorKind::WouldBlock => {
                        thread::sleep(Duration::from_millis(1));
                    }
                    Err(error) => panic!("accept should succeed: {error}"),
                }
            }
            for connection in connections {
                connection.join().expect("harness connection should join");
            }
        });

        let connection = stage_connection(&server_url, session_id);
        connection.connect().expect("connect should succeed");

        Self {
            server_url,
            connection,
            stop,
            server,
        }
    }

    fn session(&self, session_id: u64) -> DiskSession {
        DiskSession::new(
            Arc::clone(&self.connection),
            session_id,
            default_runtime_config_handle(),
        )
        .expect("session should build")
    }

    fn shutdown(self) {
        self.stop.store(true, Ordering::SeqCst);
        let _ = self.connection.close();
        let _ = self.server.join();
    }
}

fn serve_harness_connection(mut stream: TcpStream, stop: Arc<AtomicBool>) {
    expect_client_hello(&mut stream);
    stream
        .set_read_timeout(Some(Duration::from_millis(50)))
        .expect("harness stream should have a read timeout");
    let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
    let mut next_session_id = 100;
    while !stop.load(Ordering::SeqCst) {
        let frame = match read_frame_into(&mut stream, &mut buffer) {
            Ok(frame) => frame.to_vec(),
            Err(_) => continue,
        };
        let header = match parse_header(&frame) {
            Ok(header) => header,
            Err(_) => break,
        };
        let response = match header.op_code {
            ClientOperationCode::AuthStart => {
                let mut body = Vec::new();
                body.push(1);
                body.extend_from_slice(&30u16.to_be_bytes());
                body.extend_from_slice(&[5u8; 16]);
                body.extend_from_slice(&3u16.to_be_bytes());
                body.extend_from_slice(b"tok");
                Some((0, body))
            }
            ClientOperationCode::AuthFinish => Some((0, 1u64.to_be_bytes().to_vec())),
            ClientOperationCode::SessionOpen => {
                let session_id = next_session_id;
                next_session_id += 1;
                Some((session_id, Vec::new()))
            }
            ClientOperationCode::SessionDescribe => {
                let mut body = Vec::new();
                body.extend_from_slice(&4096u64.to_be_bytes());
                body.extend_from_slice(&0u16.to_be_bytes());
                body.extend_from_slice(&0u16.to_be_bytes());
                body.extend_from_slice(&[0u8; 16]);
                Some((header.session_id, body))
            }
            ClientOperationCode::SessionCloseNotice => None,
            _ => break,
        };
        let Some((session_id, body)) = response else {
            continue;
        };
        let response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: header.op_code,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: header.request_id,
            session_id,
        }
        .encode(&body);
        if write_frame(&mut stream, &response).is_err() {
            break;
        }
    }
}

impl Drop for TestHomeGuard {
    fn drop(&mut self) {
        match &self.previous_userprofile {
            Some(value) => unsafe { env::set_var("USERPROFILE", value) },
            None => unsafe { env::remove_var("USERPROFILE") },
        }
        match &self.previous_home {
            Some(value) => unsafe { env::set_var("HOME", value) },
            None => unsafe { env::remove_var("HOME") },
        }
        let _ = fs::remove_dir_all(&self.path);
    }
}

fn with_test_home<T>(name: &str, run: impl FnOnce(&Path) -> T) -> T {
    let _guard = TEST_HOME_LOCK
        .get_or_init(|| Mutex::new(()))
        .lock()
        .expect("test home lock should not be poisoned");
    let path = env::temp_dir().join(format!(
        "tauri-client-network-draft-flow-{}-{}",
        std::process::id(),
        name
    ));
    let _ = fs::remove_dir_all(&path);
    let home_guard = TestHomeGuard::new(path);
    run(&home_guard.path)
}

fn sample_metadata() -> SessionMetadata {
    SessionMetadata {
        disk_size_bytes: 4096,
        read_only: false,
        backend_id: [0; 16],
    }
}

fn sample_metadata_with_backend(backend_id: [u8; 16]) -> SessionMetadata {
    SessionMetadata {
        backend_id,
        ..sample_metadata()
    }
}

fn default_runtime_config_handle() -> network_core::config::NetworkRuntimeConfigHandle {
    network_core::config::NetworkRuntimeConfigHandle::default()
}

fn build_draft_with_item(
    draft_id: &str,
    server_url: &str,
    remote_disk_id: &str,
    session_id: u64,
) -> (NetworkCreateDraft, DiskSession) {
    let connection = stage_connection(server_url, session_id);
    let session = DiskSession::new(
        Arc::clone(&connection),
        session_id,
        default_runtime_config_handle(),
    )
    .expect("session should build");
    let session_handle = session.clone();

    let mut draft = NetworkCreateDraft::new(draft_id.to_string(), server_url.to_string());
    draft.insert_item(NetworkDraftItem {
        logical_session_id: network_core::client::LogicalSessionId::new(session_id),
        key: NetworkDiskKey::new(server_url, remote_disk_id),
        disk_name: "network-disk".to_string(),
        auth_material: TEST_CLAIM_CODE.to_string(),
        session,
        metadata: sample_metadata(),
    });

    (draft, session_handle)
}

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
            &DiskRuntimeStatus::Mounted { target_id: 7 }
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
