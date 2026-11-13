use std::sync::OnceLock;
use std::time::Instant;

use crate::error::NetworkClientError;

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct GatewayConnectionDiagnosticSnapshot {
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
    pub notice_handler_in_flight: u32,
    pub response_handler_in_flight: u32,
    pub heartbeat_request_id: u64,
    pub heartbeat_sent_age_micros: u64,
    pub heartbeat_deadline_remaining_micros: i64,
    pub last_heartbeat_response_age_micros: u64,
    pub transport: Option<TransportDiagnosticSnapshot>,
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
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
    pub bandwidth_kbps: u64,
    /// 发送方向的 cwnd/RTT 容量估计（Kbps）；0 表示还没有有效样本。
    pub capacity_kbps: u64,
    pub decoder_buffered_bytes: u64,
    pub inbound_pending: u64,
    pub driver_state: u8,
    pub last_read_progress_age_micros: u64,
    pub last_write_progress_age_micros: u64,
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct DiskSessionDiagnosticSnapshot {
    pub session_id: u64,
    pub lifecycle_state: u8,
    pub terminal_available: bool,
    pub terminal: bool,
    pub terminal_error_kind: u32,
    pub connection_alive: bool,
    pub session_active_available: bool,
    pub session_active: bool,
    pub reconnect_enabled: bool,
    pub reconnect_state: u8,
    pub reconnect_generation: u64,
    pub reconnect_attempt_count: u64,
    pub reconnect_blocked_io: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct NetworkDisconnectDiagnostic {
    pub reason_kind: u32,
    pub connection: GatewayConnectionDiagnosticSnapshot,
}

pub(crate) fn monotonic_micros() -> u64 {
    static ORIGIN: OnceLock<Instant> = OnceLock::new();
    let elapsed = ORIGIN.get_or_init(Instant::now).elapsed().as_micros();
    u64::try_from(elapsed).unwrap_or(u64::MAX)
}

pub(crate) fn elapsed_micros(now: u64, then: u64) -> u64 {
    if then == 0 {
        0
    } else {
        now.saturating_sub(then)
    }
}

pub(crate) fn remaining_micros(now: u64, deadline: u64) -> i64 {
    if deadline == 0 {
        return 0;
    }
    if deadline >= now {
        i64::try_from(deadline - now).unwrap_or(i64::MAX)
    } else {
        -i64::try_from(now - deadline).unwrap_or(i64::MAX)
    }
}

pub(crate) fn error_kind(error: &NetworkClientError) -> u32 {
    match error {
        NetworkClientError::InvalidArgument(_) => 1,
        NetworkClientError::InvalidState(_) => 2,
        NetworkClientError::UnauthorizedDisk { .. } => 3,
        NetworkClientError::OpenRejected => 4,
        NetworkClientError::InvalidIo(_) => 5,
        NetworkClientError::IoFailed => 6,
        NetworkClientError::SessionUnavailable => 7,
        NetworkClientError::AlreadyConnected => 8,
        NetworkClientError::PendingRequestConflict { .. } => 9,
        NetworkClientError::UnknownPendingRequest { .. } => 10,
        NetworkClientError::Protocol(_) => 11,
        NetworkClientError::Transport(_) => 12,
        NetworkClientError::Crypto(_) => 13,
        NetworkClientError::Unimplemented(_) => 14,
        NetworkClientError::CompressionVersionMismatch => 15,
    }
}
