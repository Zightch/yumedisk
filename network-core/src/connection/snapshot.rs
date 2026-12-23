//! Read-only diagnostic snapshot; never wait for the I/O or dispatch thread.
use super::{Connection, PendingKind, RequestMetadata, captured_micros, elapsed_micros};
use crate::diagnostics::{ConnectionDiagnosticSnapshot, TransportDiagnosticSnapshot};
use std::{sync::atomic::Ordering, time::Instant};

impl Connection {
    pub(crate) fn diagnostic_snapshot(&self) -> ConnectionDiagnosticSnapshot {
        let now = Instant::now();
        let captured = captured_micros();
        let transport = match self.metrics.try_lock() {
            Ok(metrics) => {
                let queues = self.queues.try_lock().ok();
                let queue_available = queues.is_some();
                let (q_closed, hb, urgent, normal, oldest_hb, oldest_urgent, oldest_normal) =
                    match queues.as_ref() {
                        Some(queues) => {
                            let (hb, urgent, normal) = queues.len();
                            (
                                queues.closed,
                                hb,
                                urgent,
                                normal,
                                queues
                                    .heartbeat
                                    .front()
                                    .map(|frame| elapsed_micros(now, frame.enqueued_at))
                                    .unwrap_or(0),
                                queues
                                    .urgent
                                    .front()
                                    .map(|frame| elapsed_micros(now, frame.enqueued_at))
                                    .unwrap_or(0),
                                queues
                                    .normal
                                    .front()
                                    .map(|frame| elapsed_micros(now, frame.enqueued_at))
                                    .unwrap_or(0),
                            )
                        }
                        None => (false, 0, 0, 0, 0, 0, 0),
                    };
                let transport = TransportDiagnosticSnapshot {
                    captured_micros: captured,
                    connected: metrics.connected && self.is_alive(),
                    queue_available,
                    queue_closed: q_closed || self.closed.load(Ordering::Acquire),
                    heartbeat_queue_depth: hb as u32,
                    urgent_queue_depth: urgent as u32,
                    normal_queue_depth: normal as u32,
                    oldest_heartbeat_age_micros: oldest_hb,
                    oldest_urgent_age_micros: oldest_urgent,
                    oldest_normal_age_micros: oldest_normal,
                    current_frame_priority: metrics.current_frame_priority,
                    current_frame_length: metrics.current_frame_length,
                    current_frame_sent: metrics.current_frame_sent,
                    current_frame_age_micros: metrics
                        .current_frame_started
                        .map(|started| elapsed_micros(now, started))
                        .unwrap_or(0),
                    tls_output_pending: metrics.tls_output_pending,
                    decoder_buffered_bytes: metrics.decoder_buffered_bytes,
                    inbound_pending: self.inbound_pending.load(Ordering::Acquire),
                    driver_state: metrics.driver_state,
                    last_read_progress_age_micros: metrics
                        .last_read_progress
                        .map(|instant| elapsed_micros(now, instant))
                        .unwrap_or(0),
                    last_write_progress_age_micros: metrics
                        .last_write_progress
                        .map(|instant| elapsed_micros(now, instant))
                        .unwrap_or(0),
                    read_bytes: self.bytes_read.load(Ordering::Relaxed),
                    write_bytes: self.bytes_written.load(Ordering::Relaxed),
                    estimated_bandwidth_bytes_per_second: self
                        .bandwidth_estimate_bytes_per_second()
                        .unwrap_or(0.0)
                        as u64,
                };
                Some(transport)
            }
            Err(_) => None,
        };

        let (pending_available, pending_request_count, oldest) = match self.state.try_lock() {
            Ok(state) => {
                let oldest = state
                    .pending
                    .iter()
                    .filter(|(_, pending)| pending.kind == PendingKind::Normal)
                    .min_by_key(|(_, pending)| pending.submitted_at);
                let oldest_data = oldest.map(|(id, pending)| {
                    let metadata = pending.metadata.unwrap_or(RequestMetadata {
                        offset: 0,
                        length: 0,
                    });
                    (
                        *id,
                        elapsed_micros(now, pending.submitted_at),
                        pending.op_code,
                        pending.expected_session.fixed_session_id().unwrap_or(0),
                        metadata.offset,
                        metadata.length,
                    )
                });
                (
                    true,
                    state.pending.len() as u32,
                    oldest_data.unwrap_or((0, 0, 0, 0, 0, 0)),
                )
            }
            Err(_) => (false, 0, (0, 0, 0, 0, 0, 0)),
        };

        let (
            lifecycle_available,
            lifecycle_closed,
            active_session_count,
            auth_grant_count,
            notice_queue_depth,
            heartbeat_request_id,
            heartbeat_sent_age,
            heartbeat_deadline_remaining,
            last_heartbeat_age,
        ) = match self.state.try_lock() {
            Ok(state) => {
                let now = Instant::now();
                let heartbeat_request_id = state.heartbeat_request_id;
                let sent_age = state
                    .heartbeat_sent_at
                    .map(|instant| elapsed_micros(now, instant))
                    .unwrap_or(0);
                let deadline_remaining = state
                    .heartbeat_deadline
                    .map(|deadline| {
                        if deadline > now {
                            i64::try_from(deadline.duration_since(now).as_micros())
                                .unwrap_or(i64::MAX)
                        } else {
                            -i64::try_from(now.duration_since(deadline).as_micros())
                                .unwrap_or(i64::MAX)
                        }
                    })
                    .unwrap_or(0);
                let last_age = state
                    .last_heartbeat_response_at
                    .map(|instant| elapsed_micros(now, instant))
                    .unwrap_or(0);
                (
                    true,
                    self.closed.load(Ordering::Acquire),
                    state.wire_sessions.len() as u32,
                    state.auth_grants.len() as u32,
                    self.inbound_pending.load(Ordering::Acquire),
                    heartbeat_request_id,
                    sent_age,
                    deadline_remaining,
                    last_age,
                )
            }
            Err(_) => (false, false, 0, 0, 0, 0, 0, 0, 0),
        };

        ConnectionDiagnosticSnapshot {
            captured_micros: captured,
            connected: self.is_alive(),
            pending_available,
            pending_request_count,
            oldest_request_id: oldest.0,
            oldest_request_age_micros: oldest.1,
            oldest_request_operation: oldest.2,
            oldest_request_session_id: oldest.3,
            oldest_request_offset: oldest.4,
            oldest_request_length: oldest.5,
            lifecycle_available,
            lifecycle_closed,
            auth_in_flight: self.auth_in_flight.load(Ordering::Acquire),
            open_in_flight: self.open_in_flight.load(Ordering::Acquire),
            active_session_count,
            auth_grant_count,
            notice_queue_depth,
            notice_handler_in_flight: self.notice_handler_in_flight.load(Ordering::Acquire),
            response_handler_in_flight: self.response_handler_in_flight.load(Ordering::Acquire),
            heartbeat_request_id,
            heartbeat_sent_age_micros: heartbeat_sent_age,
            heartbeat_deadline_remaining_micros: heartbeat_deadline_remaining,
            last_heartbeat_response_age_micros: last_heartbeat_age,
            transport,
        }
    }
}
