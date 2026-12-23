use super::MockShared;
use super::server::write_payload;
use crate::{
    AuthCredentials, LogicalSessionId, PayloadCodec, ReconnectPolicy, ServerUrl, SessionMetadata,
    protocol,
};
use std::{
    collections::{HashMap, HashSet},
    net::{Shutdown, SocketAddr, TcpListener, TcpStream},
    sync::{
        Arc, Mutex,
        atomic::{AtomicBool, AtomicU64, Ordering},
    },
    thread::{self, JoinHandle},
};

#[derive(Debug, Clone)]
pub struct MockGatewayConfig {
    pub disk_id: String,
    pub claim_code: String,
    pub metadata: SessionMetadata,
}

impl MockGatewayConfig {
    pub fn new(disk_id: &str, disk_size_bytes: u64, read_only: bool) -> Self {
        let disk_id = disk_id.chars().take(16).collect::<String>();
        let mut padded = disk_id.clone();
        while padded.len() < 16 {
            padded.push('0');
        }
        let claim_code = format!("{padded}{}", "s".repeat(64));
        let mut backend_id = [0u8; 16];
        for (index, byte) in padded.bytes().take(16).enumerate() {
            backend_id[index] = byte;
        }
        Self {
            disk_id: padded,
            claim_code,
            metadata: SessionMetadata {
                disk_size_bytes,
                read_only,
                backend_id,
            },
        }
    }

    pub fn with_claim_code(
        disk_id: &str,
        claim_code: impl Into<String>,
        metadata: SessionMetadata,
    ) -> Self {
        Self {
            disk_id: disk_id.to_owned(),
            claim_code: claim_code.into(),
            metadata,
        }
    }
}

pub struct MockGateway {
    addr: SocketAddr,
    server_url: ServerUrl,
    shared: Arc<MockShared>,
    accept_handle: Option<JoinHandle<()>>,
}

impl MockGateway {
    pub fn start(config: MockGatewayConfig) -> std::io::Result<Self> {
        let listener = TcpListener::bind("127.0.0.1:0")?;
        let addr = listener.local_addr()?;
        let initial_metadata = config.metadata;
        let data = vec![0u8; initial_metadata.disk_size_bytes.min(64 * 1024 * 1024) as usize];
        let mut disks = HashMap::new();
        disks.insert(config.disk_id.clone(), config.claim_code.clone());
        let shared = Arc::new(MockShared {
            stop: AtomicBool::new(false),
            server_versions: Mutex::new(vec![0, 1, 2, 3]),
            config,
            metadata: Mutex::new(initial_metadata),
            data: Mutex::new(data),
            connections: Mutex::new(Vec::new()),
            next_auth_id: AtomicU64::new(100),
            next_wire_session_id: AtomicU64::new(1),
            last_wire_session_id: AtomicU64::new(0),
            open_count: AtomicU64::new(0),
            open_rejected_count: AtomicU64::new(0),
            describe_count: AtomicU64::new(0),
            write_count: AtomicU64::new(0),
            drop_after_write: AtomicBool::new(false),
            mock_disks: Mutex::new(disks),
            reject_open_disks: Mutex::new(HashSet::new()),
            reject_next_opens: AtomicU64::new(0),
            pause_reads: AtomicBool::new(false),
            hold_reads: AtomicBool::new(false),
            pause_ack_early: AtomicBool::new(false),
            respond_heartbeat: AtomicBool::new(true),
            hold_describe: AtomicBool::new(false),
            pause_describe_response: AtomicBool::new(false),
            hold_renegotiate: AtomicBool::new(false),
            hold_resume: AtomicBool::new(false),
            selected_version_override: Mutex::new(None),
            renegotiate_status: Mutex::new(None),
            resume_status: Mutex::new(None),
            open_status: Mutex::new(None),
            auth_start_status: Mutex::new(None),
            auth_finish_status: Mutex::new(None),
            describe_status: Mutex::new(None),
            close_notices: Mutex::new(Vec::new()),
            bad_hello_response: AtomicBool::new(false),
            hold_hello_response: AtomicBool::new(false),
            pause_body_override: Mutex::new(None),
            hold_pause_response: AtomicBool::new(false),
            pause_request_count: AtomicU64::new(0),
            fatal_on_renegotiate: AtomicBool::new(false),
            hold_auth_start_disks: Mutex::new(HashSet::new()),
            hold_auth_finish: AtomicBool::new(false),
            hold_open: AtomicBool::new(false),
            auth_start_received: AtomicU64::new(0),
            auth_held_count: AtomicU64::new(0),
            heartbeat_status: Mutex::new(None),
            heartbeat_body: Mutex::new(None),
            describe_body_override: Mutex::new(None),
            read_body_override: Mutex::new(None),
            read_status: Mutex::new(None),
            write_body_override: Mutex::new(None),
            renegotiate_body_override: Mutex::new(None),
            resume_body_override: Mutex::new(None),
            open_success_body_override: Mutex::new(None),
            data_changed_with_open: AtomicBool::new(false),
            route_lost_with_open: AtomicBool::new(false),
            data_changed_with_resume: AtomicBool::new(false),
            route_lost_with_resume: AtomicBool::new(false),
            read_request_count: AtomicU64::new(0),
            write_request_count: AtomicU64::new(0),
            connection_handles: Arc::new(Mutex::new(Vec::new())),
        });
        let shared_for_accept = Arc::clone(&shared);
        let handles_for_accept = Arc::clone(&shared.connection_handles);
        let accept_handle = thread::Builder::new()
            .name("mock-gateway-accept".to_owned())
            .spawn(move || {
                super::server::accept_loop(listener, shared_for_accept, handles_for_accept)
            })?;
        let server_url = ServerUrl::parse(&format!("zydn://127.0.0.1:{}", addr.port()))
            .expect("valid mock server url");
        Ok(Self {
            addr,
            server_url,
            shared,
            accept_handle: Some(accept_handle),
        })
    }

    pub fn server_url(&self) -> &ServerUrl {
        &self.server_url
    }

    pub fn disk_id(&self) -> &str {
        &self.shared.config.disk_id
    }

    pub fn claim_code(&self) -> &str {
        &self.shared.config.claim_code
    }

    pub fn credentials(&self) -> AuthCredentials {
        AuthCredentials::from_claim_code(&self.shared.config.claim_code)
            .expect("mock claim code is valid")
    }

    pub fn open_request(
        &self,
        logical_session_id: LogicalSessionId,
        codec: Arc<dyn PayloadCodec>,
    ) -> crate::runtime::NetworkSessionRequest {
        crate::runtime::NetworkSessionRequest {
            logical_session_id,
            server_url: self.server_url.clone(),
            credentials: self.credentials(),
            reconnect: ReconnectPolicy::Auto,
            codec,
        }
    }

    pub fn set_hold_reads(&self, value: bool) {
        self.shared.hold_reads.store(value, Ordering::Release);
    }

    pub fn set_pause_ack_early(&self, value: bool) {
        self.shared.pause_ack_early.store(value, Ordering::Release);
    }

    pub fn set_respond_heartbeat(&self, value: bool) {
        self.shared
            .respond_heartbeat
            .store(value, Ordering::Release);
    }

    pub fn set_hold_describe(&self, value: bool) {
        self.shared.hold_describe.store(value, Ordering::Release);
    }

    pub fn set_pause_describe_response(&self, value: bool) {
        self.shared
            .pause_describe_response
            .store(value, Ordering::Release);
    }

    pub fn set_hold_renegotiate(&self, value: bool) {
        self.shared.hold_renegotiate.store(value, Ordering::Release);
    }

    pub fn set_hold_resume(&self, value: bool) {
        self.shared.hold_resume.store(value, Ordering::Release);
    }

    pub fn set_server_versions(&self, versions: Vec<u16>) {
        *self
            .shared
            .server_versions
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = versions;
    }

    pub fn set_selected_version_override(&self, version: Option<u16>) {
        *self
            .shared
            .selected_version_override
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = version;
    }

    pub fn set_renegotiate_status(&self, status: Option<u16>) {
        *self
            .shared
            .renegotiate_status
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = status;
    }

    pub fn set_resume_status(&self, status: Option<u16>) {
        *self
            .shared
            .resume_status
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = status;
    }

    pub fn set_open_status(&self, status: Option<u16>) {
        *self
            .shared
            .open_status
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = status;
    }

    pub fn set_auth_start_status(&self, status: Option<u16>) {
        *self
            .shared
            .auth_start_status
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = status;
    }

    pub fn set_auth_finish_status(&self, status: Option<u16>) {
        *self
            .shared
            .auth_finish_status
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = status;
    }

    pub fn set_describe_status(&self, status: Option<u16>) {
        *self
            .shared
            .describe_status
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = status;
    }

    pub fn set_metadata(&self, metadata: SessionMetadata) {
        *self
            .shared
            .metadata
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = metadata;
    }

    pub fn set_data(&self, data: Vec<u8>) {
        *self.shared.data.lock().unwrap_or_else(|e| e.into_inner()) = data;
    }

    pub fn data(&self) -> Vec<u8> {
        self.shared
            .data
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
    }

    pub fn last_wire_session_id(&self) -> Option<u64> {
        let id = self.shared.last_wire_session_id.load(Ordering::Acquire);
        (id != 0).then_some(id)
    }

    pub fn open_count(&self) -> u64 {
        self.shared.open_count.load(Ordering::Acquire)
    }

    pub fn open_rejected_count(&self) -> u64 {
        self.shared.open_rejected_count.load(Ordering::Acquire)
    }

    pub fn add_valid_disk(&self, disk_id: &str, claim_code: &str) {
        self.shared
            .mock_disks
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .insert(disk_id.to_owned(), claim_code.to_owned());
    }

    pub fn set_reject_open_for_disk(&self, disk_id: &str, reject: bool) {
        let mut rejected = self
            .shared
            .reject_open_disks
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        if reject {
            rejected.insert(disk_id.to_owned());
        } else {
            rejected.remove(disk_id);
        }
    }

    pub fn set_reject_next_opens(&self, count: u64) {
        self.shared
            .reject_next_opens
            .store(count, Ordering::Release);
    }

    pub fn set_pause_reads(&self, value: bool) {
        self.shared.pause_reads.store(value, Ordering::Release);
    }

    pub fn describe_count(&self) -> u64 {
        self.shared.describe_count.load(Ordering::Acquire)
    }

    pub fn write_count(&self) -> u64 {
        self.shared.write_count.load(Ordering::Acquire)
    }

    pub fn set_drop_after_write(&self, value: bool) {
        self.shared.drop_after_write.store(value, Ordering::Release);
    }

    pub fn close_notice_reasons(&self) -> Vec<(u64, u16)> {
        self.shared
            .close_notices
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
    }

    pub fn send_close_notice(&self, wire_session_id: u64, reason: crate::SessionCloseReason) {
        let body = protocol::build_session_close_notice_body(reason.code());
        let payload =
            protocol::build_notice(protocol::OP_SESSION_CLOSE_NOTICE, wire_session_id, &body);
        self.send_to_session(wire_session_id, &payload);
    }

    pub fn send_data_changed_notice(&self, wire_session_id: u64) {
        let payload = protocol::build_notice(
            protocol::OP_SESSION_DATA_CHANGED_NOTICE,
            wire_session_id,
            &[],
        );
        self.send_to_session(wire_session_id, &payload);
    }

    fn send_to_session(&self, wire_session_id: u64, payload: &[u8]) {
        let connections = self
            .shared
            .connections
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        for handle in connections.iter() {
            let has_session = handle
                .wire_sessions
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .contains(&wire_session_id);
            if has_session {
                let _ = write_payload(&handle.writer, payload);
            }
        }
    }

    pub fn broadcast_close_notice(&self, reason: crate::SessionCloseReason) {
        let connections = self
            .shared
            .connections
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        for handle in connections.iter() {
            let sessions: Vec<u64> = handle
                .wire_sessions
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .iter()
                .copied()
                .collect();
            for session_id in sessions {
                let body = protocol::build_session_close_notice_body(reason.code());
                let payload =
                    protocol::build_notice(protocol::OP_SESSION_CLOSE_NOTICE, session_id, &body);
                let _ = write_payload(&handle.writer, &payload);
            }
        }
    }

    pub fn set_bad_hello_response(&self, value: bool) {
        self.shared
            .bad_hello_response
            .store(value, Ordering::Release);
    }

    pub fn set_hold_hello_response(&self, value: bool) {
        self.shared
            .hold_hello_response
            .store(value, Ordering::Release);
    }

    pub fn set_hold_pause_response(&self, value: bool) {
        self.shared
            .hold_pause_response
            .store(value, Ordering::Release);
    }

    pub fn pause_request_count(&self) -> u64 {
        self.shared.pause_request_count.load(Ordering::Acquire)
    }

    pub fn set_fatal_on_renegotiate(&self, value: bool) {
        self.shared
            .fatal_on_renegotiate
            .store(value, Ordering::Release);
    }

    pub fn set_pause_body_override(&self, body: Option<Vec<u8>>) {
        *self
            .shared
            .pause_body_override
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = body;
    }

    pub fn set_hold_auth_start_for_disk(&self, disk_id: &str, hold: bool) {
        let mut disks = self
            .shared
            .hold_auth_start_disks
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        if hold {
            disks.insert(disk_id.to_owned());
        } else {
            disks.remove(disk_id);
        }
    }

    pub fn set_hold_auth_finish(&self, value: bool) {
        self.shared.hold_auth_finish.store(value, Ordering::Release);
    }

    pub fn set_hold_open(&self, value: bool) {
        self.shared.hold_open.store(value, Ordering::Release);
    }

    pub fn auth_start_received(&self) -> u64 {
        self.shared.auth_start_received.load(Ordering::Acquire)
    }

    pub fn auth_held_count(&self) -> u64 {
        self.shared.auth_held_count.load(Ordering::Acquire)
    }

    pub fn set_heartbeat_status(&self, status: Option<u16>) {
        *self
            .shared
            .heartbeat_status
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = status;
    }

    pub fn set_heartbeat_body(&self, body: Option<Vec<u8>>) {
        *self
            .shared
            .heartbeat_body
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = body;
    }

    pub fn set_describe_body_override(&self, body: Option<Vec<u8>>) {
        *self
            .shared
            .describe_body_override
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = body;
    }

    pub fn set_read_body_override(&self, body: Option<Vec<u8>>) {
        *self
            .shared
            .read_body_override
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = body;
    }

    pub fn set_read_status(&self, status: Option<u16>) {
        *self
            .shared
            .read_status
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = status;
    }

    pub fn set_write_body_override(&self, body: Option<Vec<u8>>) {
        *self
            .shared
            .write_body_override
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = body;
    }

    pub fn set_renegotiate_body_override(&self, body: Option<Vec<u8>>) {
        *self
            .shared
            .renegotiate_body_override
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = body;
    }

    pub fn set_resume_body_override(&self, body: Option<Vec<u8>>) {
        *self
            .shared
            .resume_body_override
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = body;
    }

    pub fn set_open_success_body_override(&self, body: Option<Vec<u8>>) {
        *self
            .shared
            .open_success_body_override
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = body;
    }

    pub fn set_data_changed_with_open(&self, value: bool) {
        self.shared
            .data_changed_with_open
            .store(value, Ordering::Release);
    }

    pub fn set_route_lost_with_open(&self, value: bool) {
        self.shared
            .route_lost_with_open
            .store(value, Ordering::Release);
    }

    pub fn set_data_changed_with_resume(&self, value: bool) {
        self.shared
            .data_changed_with_resume
            .store(value, Ordering::Release);
    }

    pub fn set_route_lost_with_resume(&self, value: bool) {
        self.shared
            .route_lost_with_resume
            .store(value, Ordering::Release);
    }

    pub fn read_request_count(&self) -> u64 {
        self.shared.read_request_count.load(Ordering::Acquire)
    }

    pub fn write_request_count(&self) -> u64 {
        self.shared.write_request_count.load(Ordering::Acquire)
    }

    pub fn drop_connections(&self) {
        let connections = self
            .shared
            .connections
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        for handle in connections.iter() {
            if let Ok(stream) = handle.writer.lock() {
                let _ = stream.shutdown(Shutdown::Both);
            }
        }
    }
}

impl Drop for MockGateway {
    fn drop(&mut self) {
        self.shared.stop.store(true, Ordering::Release);
        let _ = TcpStream::connect(self.addr);
        if let Some(handle) = self.accept_handle.take() {
            let _ = handle.join();
        }
        self.drop_connections();
        let handles: Vec<JoinHandle<()>> = {
            let mut guard = self
                .shared
                .connection_handles
                .lock()
                .unwrap_or_else(|e| e.into_inner());
            guard.drain(..).collect()
        };
        for handle in handles {
            let _ = handle.join();
        }
    }
}
