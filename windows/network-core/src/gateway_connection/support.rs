//! Snapshot filling, payload classification and error mapping helpers.

use super::*;

pub(super) fn fill_pending_snapshot(
    snapshot: &mut GatewayConnectionDiagnosticSnapshot,
    pending: &HashMap<u64, PendingRequest>,
    now: u64,
) {
    snapshot.pending_available = true;
    snapshot.pending_request_count = saturating_u32(pending.len());
    let Some((request_id, request)) = pending
        .iter()
        .min_by_key(|(_, request)| request.submitted_micros)
    else {
        return;
    };
    snapshot.oldest_request_id = *request_id;
    snapshot.oldest_request_age_micros = elapsed_micros(now, request.submitted_micros);
    snapshot.oldest_request_operation = request.op_code as u8;
    snapshot.oldest_request_session_id = request.session_id;
    snapshot.oldest_request_offset = request.offset;
    snapshot.oldest_request_length = request.length;
}

pub(super) fn fill_lifecycle_snapshot(
    snapshot: &mut GatewayConnectionDiagnosticSnapshot,
    lifecycle: &ConnectionLifecycle,
) {
    snapshot.lifecycle_available = true;
    snapshot.lifecycle_closed = lifecycle.closed;
    snapshot.auth_in_flight = lifecycle.auth_in_flight;
    snapshot.open_in_flight = lifecycle.open_in_flight;
    snapshot.active_session_count = saturating_u32(lifecycle.active_sessions.len());
    snapshot.auth_grant_count = saturating_u32(lifecycle.auth_grants.len());
}

pub(super) fn request_range(op_code: ClientOperationCode, payload: &[u8]) -> (u64, u64) {
    const RANGE_END: usize = 36;
    if !matches!(
        op_code,
        ClientOperationCode::ReadAt | ClientOperationCode::WriteAt
    ) || payload.len() < RANGE_END
    {
        return (0, 0);
    }
    let offset = u64::from_be_bytes(payload[24..32].try_into().expect("request offset"));
    let length = u64::from(u32::from_be_bytes(
        payload[32..36].try_into().expect("request length"),
    ));
    (offset, length)
}

pub(super) fn decrement_saturating(counter: &AtomicU32) {
    let _ = counter.try_update(Ordering::AcqRel, Ordering::Acquire, |current| {
        Some(current.saturating_sub(1))
    });
}

pub(super) fn saturating_u32(value: usize) -> u32 {
    u32::try_from(value).unwrap_or(u32::MAX)
}

/// One absolute deadline shared by every connection bootstrap step (TCP connect,
/// TLS handshake and Hello). Steps must consume the remaining time instead of
/// starting a fresh timeout of their own.
pub(super) struct BootstrapBudget {
    deadline: Instant,
}

impl BootstrapBudget {
    pub(super) fn new(timeout: Duration) -> Self {
        Self {
            deadline: Instant::now() + timeout,
        }
    }

    /// Returns the time left before the deadline, or the caller's existing
    /// timeout error once the budget is exhausted.
    pub(super) fn remaining(
        &self,
        timeout_error: impl FnOnce() -> NetworkClientError,
    ) -> Result<Duration, NetworkClientError> {
        let remaining = self.deadline.saturating_duration_since(Instant::now());
        if remaining.is_zero() {
            return Err(timeout_error());
        }
        Ok(remaining)
    }

    /// Runs one bootstrap step with the remaining budget.
    pub(super) fn run<T>(
        &self,
        timeout_error: impl FnOnce() -> NetworkClientError,
        step: impl FnOnce(Duration) -> Result<T, NetworkClientError>,
    ) -> Result<T, NetworkClientError> {
        step(self.remaining(timeout_error)?)
    }
}

pub(super) fn build_tls_client_config() -> Result<ClientConfig, NetworkClientError> {
    let native = rustls_native_certs::load_native_certs();
    let mut roots = RootCertStore::empty();
    let (added, ignored) = roots.add_parsable_certificates(native.certs);
    if added == 0 {
        let details = native
            .errors
            .into_iter()
            .map(|error| error.to_string())
            .collect::<Vec<_>>()
            .join("; ");
        return Err(NetworkClientError::Transport(format!(
            "tls-system-ca-empty: ignored={ignored}, errors={details}"
        )));
    }
    Ok(ClientConfig::builder_with_protocol_versions(&[
        &rustls::version::TLS13,
        &rustls::version::TLS12,
    ])
    .with_root_certificates(roots)
    .with_no_client_auth())
}

pub(super) fn complete_tls_handshake(
    tls_connection: &mut ClientConnection,
    stream: &mut TcpStream,
    timeout: Duration,
) -> Result<(), NetworkClientError> {
    let started = Instant::now();
    while tls_connection.is_handshaking() {
        let remaining = timeout
            .checked_sub(started.elapsed())
            .filter(|remaining| !remaining.is_zero())
            .ok_or_else(tls_handshake_timeout_error)?;
        stream
            .set_read_timeout(Some(remaining))
            .and_then(|_| stream.set_write_timeout(Some(remaining)))
            .map_err(|error| NetworkClientError::Transport(error.to_string()))?;
        if let Err(error) = tls_connection.complete_io(stream) {
            if matches!(
                error.kind(),
                std::io::ErrorKind::TimedOut | std::io::ErrorKind::WouldBlock
            ) {
                return Err(tls_handshake_timeout_error());
            }
            return Err(NetworkClientError::Transport(format!(
                "tls-handshake: {error}"
            )));
        }
    }
    Ok(())
}

pub(super) fn tls_handshake_timeout_error() -> NetworkClientError {
    NetworkClientError::Transport("tls-handshake-timeout".to_string())
}

pub(super) fn is_notice_payload(payload: &[u8]) -> bool {
    parse_header(payload)
        .map(|header| header.is_notice())
        .unwrap_or(false)
}

pub(super) fn encode_session_close_notice(
    notice: SessionCloseNotice,
) -> Result<Vec<u8>, NetworkClientError> {
    let payload = notice
        .encode_notice()
        .map_err(NetworkClientError::Protocol)?;
    let header = parse_header(&payload).map_err(NetworkClientError::Protocol)?;
    if !header.is_notice() {
        return Err(NetworkClientError::Protocol(
            ProtocolClientError::UnexpectedFlags {
                expected: crate::protocol_client::FLAG_NOTICE,
                actual: header.flags,
            },
        ));
    }
    Ok(payload)
}

pub(super) fn map_transport_error(error: TransportError) -> NetworkClientError {
    match error {
        TransportError::AlreadyConnected => NetworkClientError::AlreadyConnected,
        TransportError::ConnectionClosed | TransportError::NotConnected => {
            NetworkClientError::SessionUnavailable
        }
        other => NetworkClientError::Transport(other.to_string()),
    }
}

pub(super) fn map_hello_error(error: HelloError) -> NetworkClientError {
    match error {
        HelloError::Timeout => NetworkClientError::SessionUnavailable,
        other => NetworkClientError::Transport(other.to_string()),
    }
}

pub(super) fn validate_urgent_control_payload(
    payload: &[u8],
) -> Result<(), crate::protocol_client::ProtocolClientError> {
    let header = parse_header(payload)?;
    if is_urgent_control_header(header.op_code, header.flags) {
        return Ok(());
    }
    Err(
        crate::protocol_client::ProtocolClientError::UnexpectedOpCode {
            expected: None,
            actual: header.op_code as u8,
        },
    )
}

pub(super) fn is_heartbeat_control_payload(payload: &[u8]) -> bool {
    let Ok(header) = parse_header(payload) else {
        return false;
    };
    matches!(header.op_code, ClientOperationCode::ConnHeartbeat)
        && (header.flags == 0 || header.flags == crate::protocol_client::FLAG_RESPONSE)
}

fn is_urgent_control_header(op_code: ClientOperationCode, flags: u8) -> bool {
    match op_code {
        ClientOperationCode::AuthStart
        | ClientOperationCode::AuthFinish
        | ClientOperationCode::SessionOpen
        | ClientOperationCode::SessionDescribe
        | ClientOperationCode::SessionPause
        | ClientOperationCode::SessionResume
        | ClientOperationCode::CompactRenegotiate
        | ClientOperationCode::ConnHeartbeat => {
            flags == 0 || flags == crate::protocol_client::FLAG_RESPONSE
        }
        ClientOperationCode::SessionCloseNotice => flags == crate::protocol_client::FLAG_NOTICE,
        ClientOperationCode::SessionDataChangedNotice
        | ClientOperationCode::ReadAt
        | ClientOperationCode::WriteAt => false,
    }
}
