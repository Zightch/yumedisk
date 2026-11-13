//! Shared harness for the draft flow tests.

use super::SubmitNetworkDraftRequest;
use super::submit::commit_prepared_network_draft_submission;
use super::submit::prepare_network_draft_submission;
use super::submit::validate_network_draft_submission;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkCreateDraft;
use crate::state::network_client::NetworkDiskKey;
use crate::state::network_client::NetworkDraftItem;
use backend_rust::BackendContext;
use network_core::client::DiskSession;
use network_core::client::GatewayConnection;
use network_core::client::SessionMetadata;
use network_core::protocol::ClientOperationCode;
use network_core::protocol::FLAG_RESPONSE;
use network_core::protocol::HEADER_SIZE;
use network_core::protocol::PROTOCOL_VERSION;
use network_core::protocol::ProtocolHeader;
use network_core::protocol::ProtocolStatusCode;
use network_core::protocol::parse_header;
use network_core::test_support::expect_client_hello;
use network_core::test_support::stage_connection;
use network_core::transport::MAX_FRAME_PAYLOAD_BYTES;
use network_core::transport::read_frame_into;
use network_core::transport::write_frame;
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
            ClientOperationCode::CompactRenegotiate => {
                let mut body = Vec::new();
                body.extend_from_slice(&0u16.to_be_bytes());
                body.push(1);
                body.push(0);
                body.extend_from_slice(&0u16.to_be_bytes());
                Some((header.session_id, body))
            }
            ClientOperationCode::SessionResume => Some((header.session_id, Vec::new())),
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

mod item;
mod submission;
