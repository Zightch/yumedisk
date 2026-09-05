use std::collections::HashMap;
use std::net::TcpListener;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::thread;
use std::time::Duration;

use backend_rust::BackendContext;
use network_core::client::DiskSession;
use network_core::client::GatewayConnection;
use network_core::client::SessionMetadata;
use network_core::protocol::ClientOperationCode;
use network_core::protocol::FLAG_NOTICE;
use network_core::protocol::FLAG_RESPONSE;
use network_core::protocol::HEADER_SIZE;
use network_core::protocol::PROTOCOL_VERSION;
use network_core::protocol::ProtocolHeader;
use network_core::protocol::ProtocolStatusCode;
use network_core::protocol::SessionCloseNotice;
use network_core::protocol::parse_header;
use network_core::protocol::parse_request_header;
use network_core::test_support::expect_client_hello;
use network_core::test_support::stage_connection;
use network_core::transport::MAX_FRAME_PAYLOAD_BYTES;
use network_core::transport::read_frame_into;
use network_core::transport::write_frame;

use super::collect_network_rescan_plans;
use super::finalize_network_rescan_resolution_sessions;
use super::finish_network_rescan_plan_reservations;
use super::rescan_network_runtimes;
use super::resolve_network_rescan_plan;
use super::types::NetworkRescanCommitResult;
use super::types::NetworkRescanServerResolution;
use super::types::NetworkRescanTask;
use super::types::NetworkResolvedAction;
use super::types::PendingSessionCleanup;
use crate::network::NETWORK_BACKEND_CONFLICT_REASON;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkDiskKey;
use crate::state::network_client::OpenedNetworkDiskSession;

#[derive(Debug, Clone)]
struct ScriptedDisk {
    disk_id: String,
    auth_id: u64,
    session_id: u64,
    metadata: SessionMetadata,
}

struct ConnectedSessionHarness {
    server_url: String,
    connection: Arc<GatewayConnection>,
    stop: Arc<AtomicBool>,
    server: thread::JoinHandle<()>,
}

struct ScriptedGatewayServer {
    server_url: String,
    address: String,
    closed_sessions: Arc<Mutex<Vec<u64>>>,
    stop: Arc<AtomicBool>,
    server: thread::JoinHandle<()>,
}

fn sample_metadata() -> SessionMetadata {
    SessionMetadata {
        disk_size_bytes: 4096,
        read_only: false,
        backend_id: [0; 16],
    }
}

fn default_runtime_config_handle() -> network_core::config::NetworkRuntimeConfigHandle {
    network_core::config::NetworkRuntimeConfigHandle::default()
}

#[test]
fn rescan_plan_reservation_prevents_duplicate_inflight_work() {
    let mut runtime_store = DiskRuntimeStore::default();
    runtime_store.insert_runtime(DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
        false,
        "zydn://127.0.0.1:9023".to_string(),
        "A1b2C3d4E5f6G7h8".to_string(),
        "claim".to_string(),
        4096,
        false,
        false,
        false,
        0,
        false,
    ));
    let network_client = Mutex::new(NetworkClientState::default());

    let first = collect_network_rescan_plans(&runtime_store, &network_client);
    assert_eq!(first.len(), 1);
    assert!(collect_network_rescan_plans(&runtime_store, &network_client).is_empty());

    finish_network_rescan_plan_reservations(&network_client, &first);
    let retried = collect_network_rescan_plans(&runtime_store, &network_client);
    assert_eq!(retried.len(), 1);
    finish_network_rescan_plan_reservations(&network_client, &retried);
}

#[test]
fn rescan_plan_reserves_every_disk_for_an_endpoint_as_one_task() {
    let server_url = "zydn://127.0.0.1:9024";
    let mut runtime_store = DiskRuntimeStore::default();
    for (local_disk_id, remote_disk_id) in [
        ("disk-1", "A1b2C3d4E5f6G7h8"),
        ("disk-2", "Z9y8X7w6V5u4T3s2"),
    ] {
        runtime_store.insert_runtime(DiskRuntime::new_network(
            local_disk_id.to_string(),
            local_disk_id.to_string(),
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
    }
    let network_client = Mutex::new(NetworkClientState::default());

    let plans = collect_network_rescan_plans(&runtime_store, &network_client);

    assert_eq!(plans.len(), 1);
    assert_eq!(plans[0].tasks.len(), 2);
    assert!(collect_network_rescan_plans(&runtime_store, &network_client).is_empty());
    finish_network_rescan_plan_reservations(&network_client, &plans);
}

fn insert_plaintext_network_runtime(runtime_store: &mut DiskRuntimeStore, runtime: DiskRuntime) {
    runtime_store.insert_runtime(runtime);
}

impl ConnectedSessionHarness {
    fn new(session_id: u64) -> Self {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener
            .local_addr()
            .expect("local addr should exist")
            .to_string();
        let server_url = format!("zydn://{address}");
        let stop = Arc::new(AtomicBool::new(false));
        let stop_for_server = Arc::clone(&stop);
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            expect_client_hello(&mut stream);
            while !stop_for_server.load(Ordering::SeqCst) {
                thread::sleep(Duration::from_millis(10));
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

impl ScriptedGatewayServer {
    fn new(disks: Vec<ScriptedDisk>) -> Self {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener
            .local_addr()
            .expect("server addr should exist")
            .to_string();
        let server_url = format!("zydn://{address}");
        let closed_sessions = Arc::new(Mutex::new(Vec::new()));
        let closed_sessions_for_server = Arc::clone(&closed_sessions);
        let stop = Arc::new(AtomicBool::new(false));
        let stop_for_server = Arc::clone(&stop);
        let disks_by_id = disks
            .iter()
            .cloned()
            .map(|disk| (disk.disk_id.clone(), disk))
            .collect::<HashMap<_, _>>();
        let disks_by_auth_id = disks
            .iter()
            .cloned()
            .map(|disk| (disk.auth_id, disk))
            .collect::<HashMap<_, _>>();
        let disks_by_session_id = disks
            .into_iter()
            .map(|disk| (disk.session_id, disk))
            .collect::<HashMap<_, _>>();

        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

            while !stop_for_server.load(Ordering::SeqCst) {
                let Ok(frame) = read_frame_into(&mut stream, &mut buffer) else {
                    break;
                };
                let payload = frame.to_vec();
                let header = parse_header(&payload).expect("request header should parse");

                match header.op_code {
                    ClientOperationCode::AuthStart => {
                        let request =
                            parse_request_header(&payload).expect("auth start should parse");
                        let disk_id = std::str::from_utf8(&payload[HEADER_SIZE..])
                            .expect("disk id should be utf8")
                            .to_string();
                        let disk = disks_by_id
                            .get(&disk_id)
                            .expect("disk should exist for auth start");
                        let mut body = Vec::new();
                        body.push(1);
                        body.extend_from_slice(&30u16.to_be_bytes());
                        body.extend_from_slice(&[7u8; 16]);
                        body.extend_from_slice(&(disk.disk_id.len() as u16).to_be_bytes());
                        body.extend_from_slice(disk.disk_id.as_bytes());
                        let response = ProtocolHeader {
                            protocol_version: PROTOCOL_VERSION,
                            header_len: HEADER_SIZE as u8,
                            op_code: ClientOperationCode::AuthStart,
                            flags: FLAG_RESPONSE,
                            status_code: ProtocolStatusCode::Ok,
                            reserved: 0,
                            request_id: request.request_id,
                            session_id: 0,
                        }
                        .encode(&body);
                        write_frame(&mut stream, &response)
                            .expect("auth start response should be writable");
                    }
                    ClientOperationCode::AuthFinish => {
                        let request =
                            parse_request_header(&payload).expect("auth finish should parse");
                        let token_len = u16::from_be_bytes(
                            payload[HEADER_SIZE..HEADER_SIZE + 2]
                                .try_into()
                                .expect("token len slice should exist"),
                        ) as usize;
                        let token_start = HEADER_SIZE + 2;
                        let token_end = token_start + token_len;
                        let disk_id = std::str::from_utf8(&payload[token_start..token_end])
                            .expect("challenge token should be utf8")
                            .to_string();
                        let disk = disks_by_id
                            .get(&disk_id)
                            .expect("disk should exist for auth finish");
                        let response = ProtocolHeader {
                            protocol_version: PROTOCOL_VERSION,
                            header_len: HEADER_SIZE as u8,
                            op_code: ClientOperationCode::AuthFinish,
                            flags: FLAG_RESPONSE,
                            status_code: ProtocolStatusCode::Ok,
                            reserved: 0,
                            request_id: request.request_id,
                            session_id: 0,
                        }
                        .encode(&disk.auth_id.to_be_bytes());
                        write_frame(&mut stream, &response)
                            .expect("auth finish response should be writable");
                    }
                    ClientOperationCode::SessionOpen => {
                        let request =
                            parse_request_header(&payload).expect("session open should parse");
                        let auth_id = u64::from_be_bytes(
                            payload[HEADER_SIZE..HEADER_SIZE + 8]
                                .try_into()
                                .expect("auth id slice should exist"),
                        );
                        let disk = disks_by_auth_id
                            .get(&auth_id)
                            .expect("disk should exist for session open");
                        let response = ProtocolHeader {
                            protocol_version: PROTOCOL_VERSION,
                            header_len: HEADER_SIZE as u8,
                            op_code: ClientOperationCode::SessionOpen,
                            flags: FLAG_RESPONSE,
                            status_code: ProtocolStatusCode::Ok,
                            reserved: 0,
                            request_id: request.request_id,
                            session_id: disk.session_id,
                        }
                        .encode(&[]);
                        write_frame(&mut stream, &response)
                            .expect("session open response should be writable");
                    }
                    ClientOperationCode::SessionDescribe => {
                        let request =
                            parse_request_header(&payload).expect("session describe should parse");
                        let disk = disks_by_session_id
                            .get(&request.session_id)
                            .expect("disk should exist for describe");
                        let mut body = Vec::new();
                        body.extend_from_slice(&disk.metadata.disk_size_bytes.to_be_bytes());
                        body.extend_from_slice(&(u16::from(disk.metadata.read_only)).to_be_bytes());
                        body.extend_from_slice(&0u16.to_be_bytes());
                        body.extend_from_slice(&disk.metadata.backend_id);
                        let response = ProtocolHeader {
                            protocol_version: PROTOCOL_VERSION,
                            header_len: HEADER_SIZE as u8,
                            op_code: ClientOperationCode::SessionDescribe,
                            flags: FLAG_RESPONSE,
                            status_code: ProtocolStatusCode::Ok,
                            reserved: 0,
                            request_id: request.request_id,
                            session_id: disk.session_id,
                        }
                        .encode(&body);
                        write_frame(&mut stream, &response)
                            .expect("session describe response should be writable");
                    }
                    ClientOperationCode::SessionCloseNotice => {
                        assert_eq!(header.flags, FLAG_NOTICE);
                        let notice = SessionCloseNotice::decode_notice(&payload)
                            .expect("session close notice should decode");
                        closed_sessions_for_server
                            .lock()
                            .expect("closed session log should not be poisoned")
                            .push(notice.session_id);
                    }
                    ClientOperationCode::ConnHeartbeat => {
                        let request =
                            parse_request_header(&payload).expect("heartbeat should parse");
                        let response = ProtocolHeader {
                            protocol_version: PROTOCOL_VERSION,
                            header_len: HEADER_SIZE as u8,
                            op_code: ClientOperationCode::ConnHeartbeat,
                            flags: FLAG_RESPONSE,
                            status_code: ProtocolStatusCode::Ok,
                            reserved: 0,
                            request_id: request.request_id,
                            session_id: 0,
                        }
                        .encode(&[]);
                        write_frame(&mut stream, &response)
                            .expect("heartbeat response should be writable");
                    }
                    other => panic!("unexpected op code: {:?}", other),
                }
            }
        });

        Self {
            server_url,
            address,
            closed_sessions,
            stop,
            server,
        }
    }

    fn closed_sessions(&self) -> Vec<u64> {
        self.closed_sessions
            .lock()
            .expect("closed session log should not be poisoned")
            .clone()
    }

    fn wait_for_closed_sessions(&self, expected: &[u64]) {
        for _ in 0..50 {
            if self.closed_sessions() == expected {
                return;
            }
            thread::sleep(Duration::from_millis(10));
        }
        assert_eq!(self.closed_sessions(), expected);
    }

    fn shutdown(self) {
        self.stop.store(true, Ordering::SeqCst);
        let _ = std::net::TcpStream::connect(&self.address);
        let _ = self.server.join();
    }
}

#[test]
fn rescan_network_runtimes_skips_live_opened_session() {
    let backend = BackendContext::default();
    let harness = ConnectedSessionHarness::new(31);
    let key = NetworkDiskKey::new(&harness.server_url, "Q1w2E3r4T5y6U7i8");
    let opened_session = OpenedNetworkDiskSession {
        logical_session_id: network_core::client::LogicalSessionId::new(31),
        key: key.clone(),
        session: harness.session(31),
        metadata: sample_metadata(),
    };

    let mut network_client = NetworkClientState::default();
    network_client.insert_opened_session(opened_session);
    let network_client_mutex = Mutex::new(network_client);

    let mut runtime_store = DiskRuntimeStore::default();
    insert_plaintext_network_runtime(
        &mut runtime_store,
        DiskRuntime::new_network(
            "disk-1".to_string(),
            "network-disk".to_string(),
            false,
            harness.server_url.clone(),
            "Q1w2E3r4T5y6U7i8".to_string(),
            "claim-4".to_string(),
            4096,
            false,
            false,
            false,
            0,
            false,
        ),
    );
    runtime_store
        .find_runtime_mut("disk-1")
        .expect("runtime should exist")
        .set_network_unmounted(4096, false);

    rescan_network_runtimes(&backend, &mut runtime_store, &network_client_mutex);

    let runtime = runtime_store
        .find_runtime("disk-1")
        .expect("runtime should exist");
    assert_eq!(runtime.status(), &DiskRuntimeStatus::Unmounted);
    assert_eq!(runtime.capacity_bytes(), 4096);
    assert!(!runtime.source_read_only());
    assert!(!runtime.configured_read_only());

    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    assert!(network_client.opened_session(&key).is_some());

    harness.shutdown();
}

#[test]
fn rescan_network_runtimes_skips_consistent_mounted_runtime_when_session_is_live() {
    let backend = BackendContext::default();
    let harness = ConnectedSessionHarness::new(32);
    let key = NetworkDiskKey::new(&harness.server_url, "Q1w2E3r4T5y6U7i8");
    let opened_session = OpenedNetworkDiskSession {
        logical_session_id: network_core::client::LogicalSessionId::new(32),
        key: key.clone(),
        session: harness.session(32),
        metadata: sample_metadata(),
    };

    let mut network_client = NetworkClientState::default();
    network_client.insert_opened_session(opened_session);
    let network_client_mutex = Mutex::new(network_client);

    let mut runtime_store = DiskRuntimeStore::default();
    let mut runtime = DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
        false,
        harness.server_url.clone(),
        "Q1w2E3r4T5y6U7i8".to_string(),
        "claim-5".to_string(),
        4096,
        false,
        false,
        false,
        0,
        false,
    );
    runtime.set_mounted(7);
    insert_plaintext_network_runtime(&mut runtime_store, runtime);

    rescan_network_runtimes(&backend, &mut runtime_store, &network_client_mutex);

    let runtime = runtime_store
        .find_runtime("disk-1")
        .expect("runtime should exist");
    assert_eq!(
        runtime.status(),
        &DiskRuntimeStatus::Mounted { target_id: 7 }
    );
    assert_eq!(runtime.capacity_bytes(), 4096);
    assert!(!runtime.source_read_only());
    assert!(!runtime.configured_read_only());

    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    assert!(network_client.opened_session(&key).is_some());

    harness.shutdown();
}

#[test]
fn rescan_network_runtimes_reopens_stale_mounted_runtime_as_unmounted() {
    let backend = BackendContext::default();
    let server = ScriptedGatewayServer::new(vec![ScriptedDisk {
        disk_id: "A1b2C3d4E5f6G7h8".to_string(),
        auth_id: 81,
        session_id: 91,
        metadata: SessionMetadata {
            disk_size_bytes: 8192,
            read_only: false,
            backend_id: [2; 16],
        },
    }]);

    let stale_connection = stage_connection(&server.server_url, 41);
    let stale_session = DiskSession::new(
        Arc::clone(&stale_connection),
        41,
        default_runtime_config_handle(),
    )
    .expect("session should build");
    stale_session
        .close()
        .expect("stale session close should succeed");

    let key = NetworkDiskKey::new(&server.server_url, "A1b2C3d4E5f6G7h8");
    let mut network_client = NetworkClientState::default();
    network_client.insert_opened_session(OpenedNetworkDiskSession {
        logical_session_id: network_core::client::LogicalSessionId::new(41),
        key: key.clone(),
        session: stale_session,
        metadata: sample_metadata(),
    });
    let network_client_mutex = Mutex::new(network_client);

    let mut runtime_store = DiskRuntimeStore::default();
    let mut runtime = DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
        false,
        server.server_url.clone(),
        "A1b2C3d4E5f6G7h8".to_string(),
        "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab"
            .to_string(),
        1,
        false,
        false,
        false,
        0,
        false,
    );
    runtime.set_mounted(9);
    insert_plaintext_network_runtime(&mut runtime_store, runtime);

    rescan_network_runtimes(&backend, &mut runtime_store, &network_client_mutex);

    let runtime = runtime_store
        .find_runtime("disk-1")
        .expect("runtime should exist");
    assert_eq!(runtime.status(), &DiskRuntimeStatus::Unmounted);
    assert_eq!(runtime.capacity_bytes(), 8192);

    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    let opened_session = network_client
        .opened_session(&key)
        .expect("fresh opened session should exist");
    assert_eq!(opened_session.session.session_id(), 91);

    server.shutdown();
}

#[test]
fn rescan_network_runtimes_keeps_only_ro_when_backend_conflicts_with_rw() {
    let backend = BackendContext::default();
    let server = ScriptedGatewayServer::new(vec![
        ScriptedDisk {
            disk_id: "A1b2C3d4E5f6G7h8".to_string(),
            auth_id: 101,
            session_id: 201,
            metadata: SessionMetadata {
                disk_size_bytes: 4096,
                read_only: false,
                backend_id: [5; 16],
            },
        },
        ScriptedDisk {
            disk_id: "Z9y8X7w6V5u4T3s2".to_string(),
            auth_id: 102,
            session_id: 202,
            metadata: SessionMetadata {
                disk_size_bytes: 4096,
                read_only: true,
                backend_id: [5; 16],
            },
        },
    ]);
    let network_client_mutex = Mutex::new(NetworkClientState::default());

    let mut runtime_store = DiskRuntimeStore::default();
    insert_plaintext_network_runtime(
        &mut runtime_store,
        DiskRuntime::new_network(
            "disk-2".to_string(),
            "rw-disk".to_string(),
            false,
            server.server_url.clone(),
            "A1b2C3d4E5f6G7h8".to_string(),
            "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab"
                .to_string(),
            1,
            false,
            false,
            false,
            0,
            false,
        ),
    );
    insert_plaintext_network_runtime(
        &mut runtime_store,
        DiskRuntime::new_network(
            "disk-1".to_string(),
            "ro-disk".to_string(),
            false,
            server.server_url.clone(),
            "Z9y8X7w6V5u4T3s2".to_string(),
            "Z9y8X7w6V5u4T3s2abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab"
                .to_string(),
            1,
            false,
            false,
            false,
            0,
            false,
        ),
    );

    rescan_network_runtimes(&backend, &mut runtime_store, &network_client_mutex);

    let rw_runtime = runtime_store
        .find_runtime("disk-2")
        .expect("rw runtime should exist");
    assert_eq!(
        rw_runtime.status(),
        &DiskRuntimeStatus::Invalid {
            reason: NETWORK_BACKEND_CONFLICT_REASON.to_string(),
        }
    );

    let ro_runtime = runtime_store
        .find_runtime("disk-1")
        .expect("ro runtime should exist");
    assert_eq!(ro_runtime.status(), &DiskRuntimeStatus::Unmounted);
    assert!(ro_runtime.source_read_only());

    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    assert!(
        network_client
            .opened_session(&NetworkDiskKey::new(&server.server_url, "A1b2C3d4E5f6G7h8"))
            .is_none()
    );
    assert!(
        network_client
            .opened_session(&NetworkDiskKey::new(&server.server_url, "Z9y8X7w6V5u4T3s2"))
            .is_some()
    );

    server.wait_for_closed_sessions(&[201]);
    server.shutdown();
}

#[test]
fn rescan_network_runtimes_keeps_smallest_ro_local_disk_id_for_backend_conflict() {
    let backend = BackendContext::default();
    let server = ScriptedGatewayServer::new(vec![
        ScriptedDisk {
            disk_id: "A1b2C3d4E5f6G7h8".to_string(),
            auth_id: 111,
            session_id: 211,
            metadata: SessionMetadata {
                disk_size_bytes: 4096,
                read_only: true,
                backend_id: [6; 16],
            },
        },
        ScriptedDisk {
            disk_id: "Z9y8X7w6V5u4T3s2".to_string(),
            auth_id: 112,
            session_id: 212,
            metadata: SessionMetadata {
                disk_size_bytes: 4096,
                read_only: true,
                backend_id: [6; 16],
            },
        },
    ]);
    let network_client_mutex = Mutex::new(NetworkClientState::default());

    let mut runtime_store = DiskRuntimeStore::default();
    insert_plaintext_network_runtime(
        &mut runtime_store,
        DiskRuntime::new_network(
            "disk-10".to_string(),
            "ro-10".to_string(),
            false,
            server.server_url.clone(),
            "A1b2C3d4E5f6G7h8".to_string(),
            "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab"
                .to_string(),
            1,
            false,
            false,
            false,
            0,
            false,
        ),
    );
    insert_plaintext_network_runtime(
        &mut runtime_store,
        DiskRuntime::new_network(
            "disk-2".to_string(),
            "ro-2".to_string(),
            false,
            server.server_url.clone(),
            "Z9y8X7w6V5u4T3s2".to_string(),
            "Z9y8X7w6V5u4T3s2abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab"
                .to_string(),
            1,
            false,
            false,
            false,
            0,
            false,
        ),
    );

    rescan_network_runtimes(&backend, &mut runtime_store, &network_client_mutex);

    let losing_runtime = runtime_store
        .find_runtime("disk-10")
        .expect("disk-10 runtime should exist");
    assert_eq!(
        losing_runtime.status(),
        &DiskRuntimeStatus::Invalid {
            reason: NETWORK_BACKEND_CONFLICT_REASON.to_string(),
        }
    );

    let winner_runtime = runtime_store
        .find_runtime("disk-2")
        .expect("disk-2 runtime should exist");
    assert_eq!(winner_runtime.status(), &DiskRuntimeStatus::Unmounted);
    assert!(winner_runtime.source_read_only());

    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    assert!(
        network_client
            .opened_session(&NetworkDiskKey::new(&server.server_url, "A1b2C3d4E5f6G7h8"))
            .is_none()
    );
    assert!(
        network_client
            .opened_session(&NetworkDiskKey::new(&server.server_url, "Z9y8X7w6V5u4T3s2"))
            .is_some()
    );

    server.wait_for_closed_sessions(&[211]);
    server.shutdown();
}

#[test]
fn resolve_network_rescan_plan_returns_one_authoritative_endpoint_result() {
    let server = ScriptedGatewayServer::new(vec![
        ScriptedDisk {
            disk_id: "A1b2C3d4E5f6G7h8".to_string(),
            auth_id: 121,
            session_id: 221,
            metadata: SessionMetadata {
                disk_size_bytes: 4096,
                read_only: false,
                backend_id: [7; 16],
            },
        },
        ScriptedDisk {
            disk_id: "Z9y8X7w6V5u4T3s2".to_string(),
            auth_id: 122,
            session_id: 222,
            metadata: SessionMetadata {
                disk_size_bytes: 8192,
                read_only: true,
                backend_id: [8; 16],
            },
        },
    ]);
    let network_client_mutex = Mutex::new(NetworkClientState::default());

    let mut runtime_store = DiskRuntimeStore::default();
    insert_plaintext_network_runtime(
        &mut runtime_store,
        DiskRuntime::new_network(
            "disk-1".to_string(),
            "disk-one".to_string(),
            false,
            server.server_url.clone(),
            "A1b2C3d4E5f6G7h8".to_string(),
            "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab"
                .to_string(),
            1,
            false,
            false,
            false,
            0,
            false,
        ),
    );
    insert_plaintext_network_runtime(
        &mut runtime_store,
        DiskRuntime::new_network(
            "disk-2".to_string(),
            "disk-two".to_string(),
            false,
            server.server_url.clone(),
            "Z9y8X7w6V5u4T3s2".to_string(),
            "Z9y8X7w6V5u4T3s2abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab"
                .to_string(),
            1,
            false,
            false,
            false,
            0,
            false,
        ),
    );

    let plans = collect_network_rescan_plans(&runtime_store, &network_client_mutex);
    assert_eq!(plans.len(), 1);

    let resolution = resolve_network_rescan_plan(&network_client_mutex, &plans[0]);
    assert_eq!(resolution.actions.len(), 2);
    assert_eq!(resolution.actions[0].task.local_disk_id, "disk-1");
    assert_eq!(resolution.actions[1].task.local_disk_id, "disk-2");

    finish_network_rescan_plan_reservations(&network_client_mutex, &plans);
    server.shutdown();
}

#[test]
fn late_rescan_result_does_not_recreate_a_deleted_disk_session() {
    let server_url = "zydn://127.0.0.1:9021";
    let key = NetworkDiskKey::new(server_url, "A1b2C3d4E5f6G7h8");
    let connection = stage_connection(server_url, 51);
    let session = DiskSession::new(connection, 51, default_runtime_config_handle())
        .expect("session should build");
    let resolution = NetworkRescanServerResolution {
        actions: vec![NetworkResolvedAction {
            task: NetworkRescanTask {
                local_disk_id: "disk-1".to_string(),
                server_url: server_url.to_string(),
                remote_disk_id: "A1b2C3d4E5f6G7h8".to_string(),
                auth_material: "claim".to_string(),
                compression_enabled: false,
                was_mounted: false,
            },
            result: NetworkRescanCommitResult::SetUnmounted {
                metadata: sample_metadata(),
                session_to_insert: Some(OpenedNetworkDiskSession {
                    logical_session_id: network_core::client::LogicalSessionId::new(51),
                    key: key.clone(),
                    session,
                    metadata: sample_metadata(),
                }),
            },
            sessions_to_cleanup: Vec::new(),
        }],
    };
    let network_client_mutex = Mutex::new(NetworkClientState::default());

    finalize_network_rescan_resolution_sessions(
        &DiskRuntimeStore::default(),
        &network_client_mutex,
        resolution,
    );

    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    assert!(network_client.opened_session(&key).is_none());
}

#[test]
fn late_rescan_result_does_not_recreate_a_session_after_shutdown() {
    let server_url = "zydn://127.0.0.1:9023";
    let remote_disk_id = "A1b2C3d4E5f6G7h8";
    let key = NetworkDiskKey::new(server_url, remote_disk_id);
    let session = DiskSession::new(
        stage_connection(server_url, 71),
        71,
        default_runtime_config_handle(),
    )
    .expect("session should build");
    let resolution = NetworkRescanServerResolution {
        actions: vec![NetworkResolvedAction {
            task: NetworkRescanTask {
                local_disk_id: "disk-1".to_string(),
                server_url: server_url.to_string(),
                remote_disk_id: remote_disk_id.to_string(),
                auth_material: "claim".to_string(),
                compression_enabled: false,
                was_mounted: false,
            },
            result: NetworkRescanCommitResult::SetUnmounted {
                metadata: sample_metadata(),
                session_to_insert: Some(OpenedNetworkDiskSession {
                    logical_session_id: network_core::client::LogicalSessionId::new(71),
                    key: key.clone(),
                    session,
                    metadata: sample_metadata(),
                }),
            },
            sessions_to_cleanup: Vec::new(),
        }],
    };
    let mut runtime_store = DiskRuntimeStore::default();
    runtime_store.insert_runtime(DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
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
    let mut network_client = NetworkClientState::default();
    assert!(network_client.reserve_rescan_endpoint(server_url, std::slice::from_ref(&key)));
    let shutdown = network_client.shutdown();
    shutdown.execute();
    let network_client_mutex = Mutex::new(network_client);

    finalize_network_rescan_resolution_sessions(&runtime_store, &network_client_mutex, resolution);

    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    assert!(network_client.opened_session(&key).is_none());
    assert!(!network_client.is_reconnecting_for_disk(server_url, remote_disk_id));
}

#[test]
fn late_rescan_cleanup_does_not_remove_a_newer_logical_session() {
    let server_url = "zydn://127.0.0.1:9022";
    let remote_disk_id = "Z9y8X7w6V5u4T3s2";
    let key = NetworkDiskKey::new(server_url, remote_disk_id);
    let old_session = DiskSession::new(
        stage_connection(server_url, 61),
        61,
        default_runtime_config_handle(),
    )
    .expect("old session should build");
    let new_session = DiskSession::new(
        stage_connection(server_url, 62),
        62,
        default_runtime_config_handle(),
    )
    .expect("new session should build");

    let mut runtime_store = DiskRuntimeStore::default();
    runtime_store.insert_runtime(DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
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

    let mut network_client = NetworkClientState::default();
    network_client.insert_opened_session(OpenedNetworkDiskSession {
        logical_session_id: network_core::client::LogicalSessionId::new(62),
        key: key.clone(),
        session: new_session,
        metadata: sample_metadata(),
    });
    let network_client_mutex = Mutex::new(network_client);
    let resolution = NetworkRescanServerResolution {
        actions: vec![NetworkResolvedAction {
            task: NetworkRescanTask {
                local_disk_id: "disk-1".to_string(),
                server_url: server_url.to_string(),
                remote_disk_id: remote_disk_id.to_string(),
                auth_material: "claim".to_string(),
                compression_enabled: false,
                was_mounted: false,
            },
            result: NetworkRescanCommitResult::Invalid {
                reason: NETWORK_BACKEND_CONFLICT_REASON,
            },
            sessions_to_cleanup: vec![PendingSessionCleanup {
                opened_session: OpenedNetworkDiskSession {
                    logical_session_id: network_core::client::LogicalSessionId::new(61),
                    key: key.clone(),
                    session: old_session,
                    metadata: sample_metadata(),
                },
                remove_from_state: true,
            }],
        }],
    };

    finalize_network_rescan_resolution_sessions(&runtime_store, &network_client_mutex, resolution);

    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    assert_eq!(
        network_client
            .opened_session(&key)
            .expect("newer session should remain")
            .logical_session_id,
        network_core::client::LogicalSessionId::new(62)
    );
}
