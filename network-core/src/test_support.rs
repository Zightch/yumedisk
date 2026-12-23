//! Shared controls for the loopback gateway and client runtime fixtures.
use crate::SessionMetadata;
use std::{
    collections::{HashMap, HashSet},
    net::TcpStream,
    sync::{
        Arc, Mutex,
        atomic::{AtomicBool, AtomicU64},
    },
    thread::JoinHandle,
};

mod gateway;
mod runtime;
mod server;

pub mod frames {
    pub use crate::protocol::*;
    pub use crate::transport::FrameDecoder;
    pub use crate::transport::MAX_FRAME_PAYLOAD_BYTES;
    pub use crate::transport::encode_frame;
}

pub use gateway::{MockGateway, MockGatewayConfig};
pub use runtime::*;

struct ConnHandle {
    writer: Arc<Mutex<TcpStream>>,
    wire_sessions: Arc<Mutex<HashSet<u64>>>,
}

struct MockShared {
    stop: AtomicBool,
    config: MockGatewayConfig,
    metadata: Mutex<SessionMetadata>,
    data: Mutex<Vec<u8>>,
    connections: Mutex<Vec<ConnHandle>>,
    next_auth_id: AtomicU64,
    next_wire_session_id: AtomicU64,
    last_wire_session_id: AtomicU64,
    open_count: AtomicU64,
    open_rejected_count: AtomicU64,
    describe_count: AtomicU64,
    write_count: AtomicU64,
    drop_after_write: AtomicBool,
    mock_disks: Mutex<HashMap<String, String>>,
    reject_open_disks: Mutex<HashSet<String>>,
    reject_next_opens: AtomicU64,
    pause_reads: AtomicBool,
    hold_reads: AtomicBool,
    pause_ack_early: AtomicBool,
    respond_heartbeat: AtomicBool,
    hold_describe: AtomicBool,
    pause_describe_response: AtomicBool,
    hold_renegotiate: AtomicBool,
    hold_resume: AtomicBool,
    server_versions: Mutex<Vec<u16>>,
    selected_version_override: Mutex<Option<u16>>,
    renegotiate_status: Mutex<Option<u16>>,
    resume_status: Mutex<Option<u16>>,
    open_status: Mutex<Option<u16>>,
    auth_start_status: Mutex<Option<u16>>,
    auth_finish_status: Mutex<Option<u16>>,
    describe_status: Mutex<Option<u16>>,
    close_notices: Mutex<Vec<(u64, u16)>>,
    bad_hello_response: AtomicBool,
    hold_hello_response: AtomicBool,
    pause_body_override: Mutex<Option<Vec<u8>>>,
    hold_pause_response: AtomicBool,
    pause_request_count: AtomicU64,
    fatal_on_renegotiate: AtomicBool,
    hold_auth_start_disks: Mutex<HashSet<String>>,
    hold_auth_finish: AtomicBool,
    hold_open: AtomicBool,
    auth_start_received: AtomicU64,
    auth_held_count: AtomicU64,
    heartbeat_status: Mutex<Option<u16>>,
    heartbeat_body: Mutex<Option<Vec<u8>>>,
    describe_body_override: Mutex<Option<Vec<u8>>>,
    read_body_override: Mutex<Option<Vec<u8>>>,
    read_status: Mutex<Option<u16>>,
    write_body_override: Mutex<Option<Vec<u8>>>,
    renegotiate_body_override: Mutex<Option<Vec<u8>>>,
    resume_body_override: Mutex<Option<Vec<u8>>>,
    open_success_body_override: Mutex<Option<Vec<u8>>>,
    data_changed_with_open: AtomicBool,
    route_lost_with_open: AtomicBool,
    data_changed_with_resume: AtomicBool,
    route_lost_with_resume: AtomicBool,
    read_request_count: AtomicU64,
    write_request_count: AtomicU64,
    connection_handles: Arc<Mutex<Vec<JoinHandle<()>>>>,
}
