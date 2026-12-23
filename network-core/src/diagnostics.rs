use crate::types::LogicalSessionId;
use crate::types::SessionLifecycleState;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u16)]
pub enum NetworkDisconnectReason {
    Transport = 1,
    HeartbeatTimeout = 2,
    Protocol = 3,
    PeerClosed = 4,
    LocalClose = 5,
    ReadinessError = 6,
    GatewayShutdown = 7,
}

impl NetworkDisconnectReason {
    pub const fn code(self) -> u16 {
        self as u16
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DiskSessionDiagnosticSnapshot {
    // Session snapshot (13 product fields plus logical/wire identity).
    pub session_id: u64,
    pub logical_session_id: LogicalSessionId,
    pub wire_session_id: Option<u64>,
    pub lifecycle_state: SessionLifecycleState,
    pub terminal_available: bool,
    pub terminal: bool,
    pub terminal_error_kind: u16,
    pub connection_alive: bool,
    pub session_active_available: bool,
    pub session_active: bool,
    pub reconnect_enabled: bool,
    pub reconnect_state: u8,
    pub reconnect_generation: u64,
    pub reconnect_attempt_count: u64,
    pub reconnect_blocked_io: u64,
    pub connection: ConnectionDiagnosticSnapshot,
}

#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct ConnectionDiagnosticSnapshot {
    pub captured_micros: u64,
    pub connected: bool,
    pub pending_available: bool,
    pub pending_request_count: u32,
    pub oldest_request_id: u64,
    pub oldest_request_age_micros: u64,
    pub oldest_request_operation: u8,
    pub oldest_request_session_id: u64,
    pub oldest_request_offset: u64,
    pub oldest_request_length: u64,
    pub lifecycle_available: bool,
    pub lifecycle_closed: bool,
    pub auth_in_flight: bool,
    pub open_in_flight: bool,
    pub active_session_count: u32,
    pub auth_grant_count: u32,
    pub notice_queue_depth: u32,
    pub notice_handler_in_flight: bool,
    pub response_handler_in_flight: bool,
    pub heartbeat_request_id: u64,
    pub heartbeat_sent_age_micros: u64,
    pub heartbeat_deadline_remaining_micros: i64,
    pub last_heartbeat_response_age_micros: u64,
    pub transport: Option<TransportDiagnosticSnapshot>,
}

#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct TransportDiagnosticSnapshot {
    pub captured_micros: u64,
    pub connected: bool,
    pub queue_available: bool,
    pub queue_closed: bool,
    pub heartbeat_queue_depth: u32,
    pub urgent_queue_depth: u32,
    pub normal_queue_depth: u32,
    pub oldest_heartbeat_age_micros: u64,
    pub oldest_urgent_age_micros: u64,
    pub oldest_normal_age_micros: u64,
    pub current_frame_priority: u8,
    pub current_frame_length: u64,
    pub current_frame_sent: u64,
    pub current_frame_age_micros: u64,
    pub tls_output_pending: bool,
    pub decoder_buffered_bytes: u64,
    pub inbound_pending: u32,
    pub driver_state: u8,
    pub last_read_progress_age_micros: u64,
    pub last_write_progress_age_micros: u64,
    pub read_bytes: u64,
    pub write_bytes: u64,
    pub estimated_bandwidth_bytes_per_second: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct NetworkDisconnectDiagnostic {
    pub reason: NetworkDisconnectReason,
    /// Numeric mirror of `reason` for direct YDDR product mapping.
    pub reason_kind: u16,
    pub connection: ConnectionDiagnosticSnapshot,
}
