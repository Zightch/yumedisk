use std::collections::HashMap;
use std::collections::HashSet;
use std::fmt;
use std::net::TcpStream;
use std::panic::AssertUnwindSafe;
use std::panic::catch_unwind;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::sync::mpsc;
use std::sync::mpsc::Receiver;
use std::sync::mpsc::RecvTimeoutError;
use std::thread;
use std::time::Duration;
use std::time::Instant;
use std::time::SystemTime;

use rustls::ClientConfig;
use rustls::ClientConnection;
use rustls::RootCertStore;
use rustls::StreamOwned;
use rustls::pki_types::ServerName;

use super::error::NetworkClientError;
use super::hello_client::HELLO_IO_TIMEOUT;
use super::hello_client::HelloError;
use super::hello_client::perform_client_hello;
use super::hello_client::perform_client_hello_over_stream;
use super::protocol_client::ClientOperationCode;
use super::protocol_client::ConnHeartbeatRequest;
use super::protocol_client::ConnHeartbeatResponse;
use super::protocol_client::ProtocolClientError;
use super::protocol_client::SessionCloseNotice;
use super::protocol_client::SessionDataChangedNotice;
use super::protocol_client::parse_header;
use super::protocol_client::parse_request_header;
use super::server_url::ServerUrl;
use super::trace::TraceIoOperation;
use super::trace::TraceSpan;
use super::transport_client::TransportClient;
use super::transport_client::TransportDebugSnapshot;
use super::transport_client::TransportEndpoint;
use super::transport_client::TransportError;
use super::transport_client::configure_stream_for_transport;

#[cfg(not(test))]
const CONN_HEARTBEAT_INTERVAL: Duration = Duration::from_secs(5);
#[cfg(test)]
const CONN_HEARTBEAT_INTERVAL: Duration = Duration::from_millis(50);

#[cfg(not(test))]
const CONN_HEARTBEAT_TIMEOUT: Duration = Duration::from_secs(5);
#[cfg(test)]
const CONN_HEARTBEAT_TIMEOUT: Duration = Duration::from_millis(150);

const TLS_HANDSHAKE_TIMEOUT: Duration = Duration::from_secs(5);
const CONTROL_REQUEST_TIMEOUT: Duration = Duration::from_secs(5);
const NOTICE_QUEUE_CAPACITY: usize = 32;

// GatewayConnection is the business-level connection that multiplexes requests,
// responses, and notices on top of one framed transport session.
pub struct GatewayConnection {
    server_url: ServerUrl,
    transport: TransportClient,
    next_request_id: AtomicU64,
    pending_requests: Mutex<HashMap<u64, PendingRequest>>,
    disconnect_handler: Mutex<Option<Arc<dyn Fn() + Send + Sync>>>,
    session_notice_handler: Mutex<Option<Arc<dyn Fn(SessionCloseNotice) + Send + Sync>>>,
    session_data_changed_handler:
        Mutex<Option<Arc<dyn Fn(SessionDataChangedNotice) + Send + Sync>>>,
    lifecycle: Mutex<ConnectionLifecycle>,
    receive_loop_started: AtomicBool,
    heartbeat_loop_started: AtomicBool,
    disconnect_started: AtomicBool,
    heartbeat_debug: Mutex<HeartbeatDebugState>,
    receive_debug: Mutex<ReceiveDebugState>,
}

impl fmt::Debug for GatewayConnection {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("GatewayConnection")
            .field("server_url", &self.server_url)
            .field("pending_request_count", &self.pending_request_count())
            .field("phase", &self.phase_name())
            .field("auth_grant_count", &self.auth_grant_count())
            .field("active_session_count", &self.active_session_count())
            .field("is_connected", &self.is_connected())
            .finish()
    }
}

#[derive(Debug)]
struct PendingRequest {
    op_code: ClientOperationCode,
    session_id: u64,
    offset: Option<u64>,
    length: Option<u32>,
    enqueued_at: Instant,
    response_tx: mpsc::SyncSender<Result<Vec<u8>, NetworkClientError>>,
}

#[derive(Debug, Default)]
struct HeartbeatDebugState {
    last_sent_at: Option<Instant>,
    last_response_at: Option<Instant>,
    deadline: Option<Instant>,
    request_id: Option<u64>,
    waiting: bool,
}

#[derive(Debug, Default)]
struct ReceiveDebugState {
    phase: String,
    phase_since: Option<Instant>,
    op_code: Option<ClientOperationCode>,
    request_id: Option<u64>,
}

#[derive(Debug)]
#[allow(dead_code)]
pub(crate) struct GatewayConnectionDebugSnapshot {
    pub captured_at: SystemTime,
    pub server: String,
    pub connected: bool,
    pub pending_requests: usize,
    pub oldest_pending_age: Duration,
    pub oldest_pending_op: Option<ClientOperationCode>,
    pub oldest_pending_request_id: Option<u64>,
    pub oldest_pending_session_id: Option<u64>,
    pub oldest_pending_offset: Option<u64>,
    pub oldest_pending_length: Option<u32>,
    pub auth_in_flight: bool,
    pub open_in_flight: bool,
    pub active_sessions: usize,
    pub auth_grants: usize,
    pub receive_loop_started: bool,
    pub heartbeat_loop_started: bool,
    pub heartbeat_waiting: bool,
    pub heartbeat_request_id: Option<u64>,
    pub heartbeat_last_sent_age: Duration,
    pub heartbeat_last_response_age: Duration,
    pub heartbeat_deadline_remaining: Duration,
    pub receive_phase: String,
    pub receive_phase_age: Duration,
    pub receive_op_code: Option<ClientOperationCode>,
    pub receive_request_id: Option<u64>,
    pub transport: TransportDebugSnapshot,
}

#[derive(Debug)]
pub(crate) struct GatewayResponseFuture {
    response_rx: Receiver<Result<Vec<u8>, NetworkClientError>>,
}

#[derive(Debug)]
enum GatewayResponseWaitError {
    Timeout,
    Disconnected,
    Response(NetworkClientError),
}

#[derive(Debug, Default)]
struct ConnectionLifecycle {
    closed: bool,
    auth_in_flight: bool,
    open_in_flight: bool,
    active_sessions: HashSet<u64>,
    auth_grants: HashMap<u64, String>,
}

impl GatewayResponseFuture {
    pub(crate) fn recv(self) -> Result<Vec<u8>, NetworkClientError> {
        self.response_rx
            .recv()
            .unwrap_or(Err(NetworkClientError::SessionUnavailable))
    }

    pub(crate) fn recv_timeout(self, timeout: Duration) -> Result<Vec<u8>, NetworkClientError> {
        match self.response_rx.recv_timeout(timeout) {
            Ok(result) => result,
            Err(_) => Err(NetworkClientError::SessionUnavailable),
        }
    }

    fn recv_timeout_for_control(
        self,
        timeout: Duration,
    ) -> Result<Vec<u8>, GatewayResponseWaitError> {
        match self.response_rx.recv_timeout(timeout) {
            Ok(Ok(payload)) => Ok(payload),
            Ok(Err(error)) => Err(GatewayResponseWaitError::Response(error)),
            Err(RecvTimeoutError::Timeout) => Err(GatewayResponseWaitError::Timeout),
            Err(RecvTimeoutError::Disconnected) => Err(GatewayResponseWaitError::Disconnected),
        }
    }
}

impl GatewayConnection {
    pub fn new(server_url: ServerUrl) -> Arc<Self> {
        Self::new_with_trace_directory(server_url, None)
    }

    pub fn new_with_trace_directory(
        server_url: ServerUrl,
        trace_directory: Option<PathBuf>,
    ) -> Arc<Self> {
        let endpoint = TransportEndpoint::new(server_url.address().to_string());
        Arc::new(Self {
            transport: match trace_directory {
                Some(directory) => {
                    TransportClient::new_with_trace_directory(endpoint, Some(directory))
                }
                None => TransportClient::new(endpoint),
            },
            server_url,
            next_request_id: AtomicU64::new(1),
            pending_requests: Mutex::new(HashMap::new()),
            disconnect_handler: Mutex::new(None),
            session_notice_handler: Mutex::new(None),
            session_data_changed_handler: Mutex::new(None),
            lifecycle: Mutex::new(ConnectionLifecycle::default()),
            receive_loop_started: AtomicBool::new(false),
            heartbeat_loop_started: AtomicBool::new(false),
            disconnect_started: AtomicBool::new(false),
            heartbeat_debug: Mutex::new(HeartbeatDebugState::default()),
            receive_debug: Mutex::new(ReceiveDebugState::default()),
        })
    }

    #[cfg(any(test, feature = "test-support"))]
    pub fn new_test_plaintext(server_url: &str) -> Arc<Self> {
        let server_url = ServerUrl::parse(server_url)
            .expect("test server URL should be a valid plaintext server URL");
        assert!(
            !server_url.tls_enabled(),
            "plaintext test connection requires zydn scheme"
        );
        Self::new(server_url)
    }

    pub fn server_url(&self) -> &ServerUrl {
        &self.server_url
    }

    pub fn connect(self: &Arc<Self>) -> Result<(), NetworkClientError> {
        let mut stream = self.transport.open_stream().map_err(map_transport_error)?;
        if self.server_url.tls_enabled() {
            let server_name = self.server_url.server_name();
            let tls_config = build_tls_client_config()?;
            let server_name = ServerName::try_from(server_name.to_owned()).map_err(|error| {
                NetworkClientError::Transport(format!("tls-server-name: {error}"))
            })?;
            let mut tls_connection = ClientConnection::new(Arc::new(tls_config), server_name)
                .map_err(|error| NetworkClientError::Transport(format!("tls-config: {error}")))?;
            complete_tls_handshake(&mut tls_connection, &mut stream, TLS_HANDSHAKE_TIMEOUT)?;
            let shutdown_stream = stream
                .try_clone()
                .map_err(|error| NetworkClientError::Transport(error.to_string()))?;
            let mut tls_stream = StreamOwned::new(tls_connection, stream);
            tls_stream
                .sock
                .set_read_timeout(Some(HELLO_IO_TIMEOUT))
                .and_then(|_| tls_stream.sock.set_write_timeout(Some(HELLO_IO_TIMEOUT)))
                .map_err(|error| NetworkClientError::Transport(error.to_string()))?;
            if let Err(error) = perform_client_hello_over_stream(&mut tls_stream) {
                return Err(map_hello_error(error));
            }
            configure_stream_for_transport(&tls_stream.sock).map_err(map_transport_error)?;
            self.transport
                .connect_with_wrapped_stream(tls_stream, shutdown_stream)
                .map_err(map_transport_error)?;
        } else {
            if let Err(error) = perform_client_hello(&mut stream) {
                let _ = stream.shutdown(std::net::Shutdown::Both);
                return Err(map_hello_error(error));
            }
            self.transport
                .connect_with_stream(stream)
                .map_err(map_transport_error)?;
        }
        self.start_receive_loop();
        self.start_heartbeat_loop();
        Ok(())
    }

    pub fn is_connected(&self) -> bool {
        self.transport.is_connected()
    }

    pub fn close(&self) -> Result<(), NetworkClientError> {
        self.transport.close().map_err(map_transport_error)?;
        self.handle_disconnect(NetworkClientError::SessionUnavailable);
        Ok(())
    }

    pub fn set_session_notice_handler(
        &self,
        handler: Option<Arc<dyn Fn(SessionCloseNotice) + Send + Sync>>,
    ) {
        *self
            .session_notice_handler
            .lock()
            .expect("session_notice_handler poisoned") = handler;
    }

    pub fn set_session_data_changed_handler(
        &self,
        handler: Option<Arc<dyn Fn(SessionDataChangedNotice) + Send + Sync>>,
    ) {
        *self
            .session_data_changed_handler
            .lock()
            .expect("session_data_changed_handler poisoned") = handler;
    }

    pub fn set_disconnect_handler(&self, handler: Option<Arc<dyn Fn() + Send + Sync>>) {
        *self
            .disconnect_handler
            .lock()
            .expect("disconnect_handler poisoned") = handler;
    }

    pub(crate) fn allocate_request_id(&self) -> u64 {
        loop {
            let request_id = self.next_request_id.fetch_add(1, Ordering::Relaxed);
            if request_id != 0 {
                return request_id;
            }
        }
    }

    pub(crate) fn send_request(
        &self,
        payload: Vec<u8>,
    ) -> Result<GatewayResponseFuture, NetworkClientError> {
        self.send_request_with_priority(payload, false)
    }

    pub(crate) fn send_urgent_control_request(
        &self,
        payload: Vec<u8>,
    ) -> Result<GatewayResponseFuture, NetworkClientError> {
        self.send_request_with_priority(payload, true)
    }

    pub(crate) fn trace_scsi_request(
        &self,
        operation: TraceIoOperation,
        session_id: u64,
        offset: u64,
        length: u32,
    ) -> TraceSpan {
        self.transport
            .trace_scsi_request(operation, session_id, offset, length)
    }

    fn send_request_with_priority(
        &self,
        payload: Vec<u8>,
        urgent: bool,
    ) -> Result<GatewayResponseFuture, NetworkClientError> {
        let header = parse_request_header(&payload).map_err(NetworkClientError::Protocol)?;
        let (response_tx, response_rx) = mpsc::sync_channel(1);

        {
            let mut pending = self
                .pending_requests
                .lock()
                .expect("pending_requests poisoned");
            if pending.contains_key(&header.request_id) {
                return Err(NetworkClientError::PendingRequestConflict {
                    request_id: header.request_id,
                });
            }
            pending.insert(
                header.request_id,
                PendingRequest {
                    op_code: header.op_code,
                    session_id: header.session_id,
                    offset: request_io_offset(&header.op_code, &payload),
                    length: request_io_length(&header.op_code, &payload),
                    enqueued_at: Instant::now(),
                    response_tx,
                },
            );
        }

        let send_result = if urgent {
            self.transport.send_urgent_control(payload)
        } else {
            self.transport.send_payload(payload)
        };
        if let Err(error) = send_result {
            let error = map_transport_error(error);
            let _ = self.take_pending_request(header.request_id);
            if urgent
                && matches!(
                    &error,
                    NetworkClientError::SessionUnavailable | NetworkClientError::Transport(_)
                )
            {
                self.handle_disconnect(error.clone());
            }
            return Err(error);
        }

        Ok(GatewayResponseFuture { response_rx })
    }

    pub(crate) fn debug_snapshot(&self) -> GatewayConnectionDebugSnapshot {
        let now = Instant::now();
        let (pending_requests, oldest_pending) = {
            let pending = self
                .pending_requests
                .lock()
                .expect("pending_requests poisoned");
            let oldest = pending
                .iter()
                .min_by_key(|(_, request)| request.enqueued_at)
                .map(|(request_id, request)| {
                    (
                        *request_id,
                        request.op_code,
                        request.session_id,
                        request.offset,
                        request.length,
                        now.saturating_duration_since(request.enqueued_at),
                    )
                });
            (pending.len(), oldest)
        };
        let (auth_in_flight, open_in_flight, active_sessions, auth_grants) = {
            let lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
            (
                lifecycle.auth_in_flight,
                lifecycle.open_in_flight,
                lifecycle.active_sessions.len(),
                lifecycle.auth_grants.len(),
            )
        };
        let heartbeat = self
            .heartbeat_debug
            .lock()
            .expect("heartbeat debug state poisoned");
        let receive = self
            .receive_debug
            .lock()
            .expect("receive debug state poisoned");
        GatewayConnectionDebugSnapshot {
            captured_at: SystemTime::now(),
            server: self.server_url.address().to_string(),
            connected: self.is_connected(),
            pending_requests,
            oldest_pending_age: oldest_pending.map_or(Duration::ZERO, |value| value.5),
            oldest_pending_op: oldest_pending.map(|value| value.1),
            oldest_pending_request_id: oldest_pending.map(|value| value.0),
            oldest_pending_session_id: oldest_pending.map(|value| value.2),
            oldest_pending_offset: oldest_pending.and_then(|value| value.3),
            oldest_pending_length: oldest_pending.and_then(|value| value.4),
            auth_in_flight,
            open_in_flight,
            active_sessions,
            auth_grants,
            receive_loop_started: self.receive_loop_started.load(Ordering::Acquire),
            heartbeat_loop_started: self.heartbeat_loop_started.load(Ordering::Acquire),
            heartbeat_waiting: heartbeat.waiting,
            heartbeat_request_id: heartbeat.request_id,
            heartbeat_last_sent_age: heartbeat
                .last_sent_at
                .map_or(Duration::ZERO, |value| now.saturating_duration_since(value)),
            heartbeat_last_response_age: heartbeat
                .last_response_at
                .map_or(Duration::ZERO, |value| now.saturating_duration_since(value)),
            heartbeat_deadline_remaining: heartbeat
                .deadline
                .map_or(Duration::ZERO, |value| value.saturating_duration_since(now)),
            receive_phase: receive.phase.clone(),
            receive_phase_age: receive
                .phase_since
                .map_or(Duration::ZERO, |value| now.saturating_duration_since(value)),
            receive_op_code: receive.op_code,
            receive_request_id: receive.request_id,
            transport: self.transport.debug_snapshot(),
        }
    }

    pub(crate) fn send_request_and_wait(
        &self,
        payload: Vec<u8>,
    ) -> Result<Vec<u8>, NetworkClientError> {
        self.send_request(payload)?.recv()
    }

    pub(crate) fn send_urgent_control_request_and_wait(
        &self,
        payload: Vec<u8>,
    ) -> Result<Vec<u8>, NetworkClientError> {
        self.send_urgent_control_request_and_wait_with_timeout(payload, CONTROL_REQUEST_TIMEOUT)
    }

    fn send_urgent_control_request_and_wait_with_timeout(
        &self,
        payload: Vec<u8>,
        timeout: Duration,
    ) -> Result<Vec<u8>, NetworkClientError> {
        match self
            .send_urgent_control_request(payload)?
            .recv_timeout_for_control(timeout)
        {
            Ok(payload) => Ok(payload),
            Err(GatewayResponseWaitError::Response(error)) => Err(error),
            Err(GatewayResponseWaitError::Disconnected) => {
                Err(NetworkClientError::SessionUnavailable)
            }
            Err(GatewayResponseWaitError::Timeout) => {
                self.handle_disconnect(NetworkClientError::SessionUnavailable);
                Err(NetworkClientError::SessionUnavailable)
            }
        }
    }

    pub(crate) fn send_session_close_notice(
        &self,
        notice: SessionCloseNotice,
    ) -> Result<(), NetworkClientError> {
        let payload = notice
            .encode_notice()
            .map_err(NetworkClientError::Protocol)?;
        let header = parse_header(&payload).map_err(NetworkClientError::Protocol)?;
        if !header.is_notice() {
            return Err(NetworkClientError::Protocol(
                ProtocolClientError::UnexpectedFlags {
                    expected: super::protocol_client::FLAG_NOTICE,
                    actual: header.flags,
                },
            ));
        }
        self.transport
            .send_urgent_control(payload)
            .map_err(map_transport_error)
    }

    pub(crate) fn pending_request_count(&self) -> usize {
        self.pending_requests
            .lock()
            .expect("pending_requests poisoned")
            .len()
    }

    pub(crate) fn begin_auth(&self) -> Result<(), NetworkClientError> {
        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        if self.is_connection_closing()
            || lifecycle.closed
            || lifecycle.auth_in_flight
            || lifecycle.open_in_flight
        {
            return Err(NetworkClientError::InvalidState("auth_start"));
        }

        lifecycle.auth_in_flight = true;
        Ok(())
    }

    pub(crate) fn fail_auth(&self) {
        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        lifecycle.auth_in_flight = false;
    }

    pub(crate) fn finish_auth(&self) -> Result<(), NetworkClientError> {
        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        if self.is_connection_closing()
            || lifecycle.closed
            || !lifecycle.auth_in_flight
            || lifecycle.open_in_flight
        {
            return Err(NetworkClientError::InvalidState("auth_finish"));
        }

        lifecycle.auth_in_flight = false;
        Ok(())
    }

    pub(crate) fn begin_session_open(&self) -> Result<(), NetworkClientError> {
        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        if self.is_connection_closing()
            || lifecycle.closed
            || lifecycle.auth_in_flight
            || lifecycle.open_in_flight
        {
            return Err(NetworkClientError::InvalidState("session_open"));
        }

        lifecycle.open_in_flight = true;
        Ok(())
    }

    pub(crate) fn finish_session_open(&self, session_id: u64) -> Result<(), NetworkClientError> {
        if session_id == 0 {
            return Err(NetworkClientError::InvalidArgument("session_id"));
        }

        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        if lifecycle.closed || !lifecycle.open_in_flight || lifecycle.auth_in_flight {
            return Err(NetworkClientError::InvalidState("session_open"));
        }

        lifecycle.open_in_flight = false;
        lifecycle.active_sessions.insert(session_id);
        Ok(())
    }

    pub(crate) fn register_auth_grant(
        &self,
        auth_id: u64,
        disk_id: String,
    ) -> Result<(), NetworkClientError> {
        if auth_id == 0 {
            return Err(NetworkClientError::InvalidArgument("auth_id"));
        }
        if disk_id.is_empty() {
            return Err(NetworkClientError::InvalidArgument("disk_id"));
        }

        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        if lifecycle.closed {
            return Err(NetworkClientError::InvalidState("connection_closed"));
        }
        lifecycle.auth_grants.insert(auth_id, disk_id);
        Ok(())
    }

    pub(crate) fn consume_auth_grant(&self, auth_id: u64) -> bool {
        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        if lifecycle.closed {
            return false;
        }
        lifecycle.auth_grants.remove(&auth_id).is_some()
    }

    pub fn discard_auth_grant(&self, auth_id: u64) -> bool {
        self.consume_auth_grant(auth_id)
    }

    pub(crate) fn auth_grant_count(&self) -> usize {
        self.lifecycle
            .lock()
            .expect("lifecycle poisoned")
            .auth_grants
            .len()
    }

    pub fn should_close_after_session_close(&self) -> bool {
        let lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        lifecycle.closed
            || (!lifecycle.auth_in_flight
                && !lifecycle.open_in_flight
                && lifecycle.active_sessions.is_empty()
                && lifecycle.auth_grants.is_empty())
    }

    pub(crate) fn fail_session_open(&self) {
        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        lifecycle.open_in_flight = false;
    }

    pub(crate) fn is_session_active(&self, session_id: u64) -> bool {
        self.lifecycle
            .lock()
            .expect("lifecycle poisoned")
            .active_sessions
            .contains(&session_id)
    }

    pub(crate) fn clear_session(&self, session_id: u64) {
        self.lifecycle
            .lock()
            .expect("lifecycle poisoned")
            .active_sessions
            .remove(&session_id);
    }

    pub fn phase_name(&self) -> &'static str {
        let lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        if lifecycle.auth_in_flight {
            "auth-pending"
        } else if lifecycle.open_in_flight {
            "session-open-pending"
        } else {
            "idle"
        }
    }

    fn active_session_count(&self) -> usize {
        self.lifecycle
            .lock()
            .expect("lifecycle poisoned")
            .active_sessions
            .len()
    }

    fn reset_lifecycle(&self) {
        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        lifecycle.closed = true;
        lifecycle.auth_in_flight = false;
        lifecycle.open_in_flight = false;
        lifecycle.active_sessions.clear();
        lifecycle.auth_grants.clear();
    }

    fn is_connection_closing(&self) -> bool {
        self.disconnect_started.load(Ordering::Acquire)
            || (self.receive_loop_started.load(Ordering::Acquire) && !self.transport.is_connected())
    }

    fn handle_disconnect(&self, error: NetworkClientError) {
        if self
            .disconnect_started
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            self.transport.record_diagnostic_event(
                0,
                "gateway",
                "disconnect_suppressed",
                format_args!("error={}", error),
            );
            return;
        }
        let incident_id = self.transport.begin_diagnostic_incident(&error.to_string());
        self.transport.record_diagnostic_event(
            incident_id,
            "gateway",
            "handle_disconnect_enter",
            format_args!("error={}", error),
        );
        let snapshot = self.debug_snapshot();
        self.transport.record_diagnostic_event(
            incident_id,
            "gateway",
            "pre_close_snapshot",
            format_args!("snapshot={:?}", snapshot),
        );
        self.record_pending_diagnostic(incident_id);
        let report = format!(
            "drop-debug role=rust-client reason={} snapshot={:?}",
            error, snapshot
        );
        self.transport.record_drop_debug();
        self.transport.write_drop_debug(&report);
        self.transport.record_diagnostic_event(
            incident_id,
            "gateway",
            "drop_debug_written",
            format_args!("report_bytes={}", report.len()),
        );
        eprintln!("{}", report);
        self.transport
            .record_diagnostic_event(incident_id, "gateway", "transport_close_begin", "");
        let close_result = self.transport.close();
        self.transport.record_diagnostic_event(
            incident_id,
            "gateway",
            "transport_close_end",
            format_args!("result={:?}", close_result),
        );
        self.fail_all_pending(error.clone(), incident_id);
        self.reset_lifecycle();
        self.transport
            .record_diagnostic_event(incident_id, "gateway", "lifecycle_reset", "");
        let disconnect_handler = self
            .disconnect_handler
            .lock()
            .expect("disconnect_handler poisoned")
            .clone();
        if let Some(handler) = disconnect_handler {
            self.transport.record_diagnostic_event(
                incident_id,
                "gateway",
                "disconnect_handler_begin",
                "",
            );
            handler();
            self.transport.record_diagnostic_event(
                incident_id,
                "gateway",
                "disconnect_handler_end",
                "",
            );
        }
        self.transport.end_diagnostic_incident(incident_id);
    }

    fn start_receive_loop(self: &Arc<Self>) {
        if self
            .receive_loop_started
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            return;
        }

        let connection = Arc::clone(self);
        let (notice_tx, notice_rx) = mpsc::sync_channel::<Vec<u8>>(NOTICE_QUEUE_CAPACITY);
        let notice_connection = Arc::clone(self);
        thread::spawn(move || {
            while let Ok(payload) = notice_rx.recv() {
                if !notice_connection.is_connected() {
                    return;
                }
                notice_connection.mark_receive_dispatch(&payload);
                let dispatch = catch_unwind(AssertUnwindSafe(|| {
                    notice_connection.dispatch_response(payload)
                }));
                match dispatch {
                    Ok(Ok(())) => notice_connection.clear_receive_dispatch(),
                    Ok(Err(error)) => {
                        notice_connection.handle_disconnect(error);
                        return;
                    }
                    Err(_) => {
                        notice_connection.handle_disconnect(NetworkClientError::SessionUnavailable);
                        return;
                    }
                }
            }
        });

        thread::spawn(move || {
            loop {
                connection.mark_receive_wait();
                match connection.transport.recv_payload() {
                    Ok(payload) => {
                        connection.mark_receive_dispatch(&payload);
                        if is_notice_payload(&payload) {
                            connection.clear_receive_dispatch();
                            if notice_tx.try_send(payload).is_err() {
                                connection
                                    .handle_disconnect(NetworkClientError::SessionUnavailable);
                                return;
                            }
                        } else if let Err(error) = connection.dispatch_response(payload) {
                            connection.handle_disconnect(error);
                            return;
                        } else {
                            connection.clear_receive_dispatch();
                        }
                    }
                    Err(error) => {
                        connection.transport.record_diagnostic_transport_error(
                            0,
                            "recv_payload",
                            "application_return",
                            &error,
                        );
                        connection.handle_disconnect(map_transport_error(error));
                        return;
                    }
                }
            }
        });
    }

    fn start_heartbeat_loop(self: &Arc<Self>) {
        if self
            .heartbeat_loop_started
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            return;
        }

        let connection = Arc::clone(self);
        thread::spawn(move || {
            loop {
                thread::sleep(CONN_HEARTBEAT_INTERVAL);
                if !connection.is_connected() {
                    return;
                }

                let request_id = connection.allocate_request_id();
                let payload = match ConnHeartbeatRequest.encode_request(request_id) {
                    Ok(payload) => payload,
                    Err(error) => {
                        connection.handle_disconnect(NetworkClientError::Protocol(error));
                        return;
                    }
                };
                let future = match connection.send_urgent_control_request(payload) {
                    Ok(future) => future,
                    Err(error) => {
                        connection.handle_disconnect(error);
                        return;
                    }
                };
                connection.mark_heartbeat_sent(request_id);
                let response = match future.recv_timeout(CONN_HEARTBEAT_TIMEOUT) {
                    Ok(response) => response,
                    Err(error) => {
                        connection.handle_disconnect(error);
                        return;
                    }
                };
                if let Err(error) = ConnHeartbeatResponse::decode_response(&response, request_id) {
                    connection.handle_disconnect(NetworkClientError::Protocol(error));
                    return;
                }
                connection.mark_heartbeat_response();
            }
        });
    }

    fn dispatch_response(&self, payload: Vec<u8>) -> Result<(), NetworkClientError> {
        let header = parse_header(&payload).map_err(NetworkClientError::Protocol)?;
        if header.op_code == ClientOperationCode::SessionCloseNotice {
            let notice = SessionCloseNotice::decode_notice(&payload)
                .map_err(NetworkClientError::Protocol)?;
            self.clear_session(notice.session_id);
            let handler = self
                .session_notice_handler
                .lock()
                .expect("session_notice_handler poisoned")
                .clone();
            if let Some(handler) = handler {
                handler(notice);
            }
            return Ok(());
        }
        if header.op_code == ClientOperationCode::SessionDataChangedNotice {
            let notice = SessionDataChangedNotice::decode_notice(&payload)
                .map_err(NetworkClientError::Protocol)?;
            if !self.is_session_active(notice.session_id) {
                return Ok(());
            }
            let handler = self
                .session_data_changed_handler
                .lock()
                .expect("session_data_changed_handler poisoned")
                .clone();
            if let Some(handler) = handler {
                handler(notice);
            }
            return Ok(());
        }
        if !header.is_response() {
            return Err(NetworkClientError::Protocol(
                super::protocol_client::ProtocolClientError::UnexpectedFlags {
                    expected: super::protocol_client::FLAG_RESPONSE,
                    actual: header.flags,
                },
            ));
        }

        let pending = self.take_pending_request(header.request_id).ok_or(
            NetworkClientError::UnknownPendingRequest {
                request_id: header.request_id,
            },
        )?;
        let response_duration = pending.enqueued_at.elapsed();

        if header.op_code != pending.op_code {
            let error = NetworkClientError::Protocol(
                super::protocol_client::ProtocolClientError::UnexpectedOpCode {
                    expected: Some(pending.op_code),
                    actual: header.op_code as u8,
                },
            );
            self.transport.trace_request_response(
                header.request_id,
                pending.session_id,
                header.op_code,
                pending.offset,
                pending.length,
                response_duration,
                false,
            );
            let _ = pending.response_tx.send(Err(error));
            return Ok(());
        }

        self.transport.trace_request_response(
            header.request_id,
            pending.session_id,
            pending.op_code,
            pending.offset,
            pending.length,
            response_duration,
            true,
        );
        let _ = pending.response_tx.send(Ok(payload));
        Ok(())
    }

    fn take_pending_request(&self, request_id: u64) -> Option<PendingRequest> {
        self.pending_requests
            .lock()
            .expect("pending_requests poisoned")
            .remove(&request_id)
    }

    fn record_pending_diagnostic(&self, incident_id: u64) {
        let now = Instant::now();
        let pending = self
            .pending_requests
            .lock()
            .expect("pending_requests poisoned")
            .iter()
            .map(|(request_id, request)| {
                (
                    *request_id,
                    request.op_code,
                    request.session_id,
                    request.offset,
                    request.length,
                    now.saturating_duration_since(request.enqueued_at),
                )
            })
            .collect::<Vec<_>>();
        for (request_id, op_code, session_id, offset, length, age) in pending {
            self.transport.record_diagnostic_event(
                incident_id,
                "gateway",
                "pending_request_snapshot",
                format_args!(
                    "request_id={} op_code={:?} session_id={} offset={:?} length={:?} age_ms={}",
                    request_id,
                    op_code,
                    session_id,
                    offset,
                    length,
                    age.as_millis(),
                ),
            );
        }
    }

    fn fail_all_pending(&self, error: NetworkClientError, incident_id: u64) {
        let pending = {
            let mut pending = self
                .pending_requests
                .lock()
                .expect("pending_requests poisoned");
            pending.drain().collect::<Vec<_>>()
        };

        for (request_id, request) in pending {
            self.transport.record_diagnostic_event(
                incident_id,
                "gateway",
                "pending_request_failed",
                format_args!(
                    "request_id={} op_code={:?} session_id={} age_ms={} error={}",
                    request_id,
                    request.op_code,
                    request.session_id,
                    request.enqueued_at.elapsed().as_millis(),
                    error,
                ),
            );
            let _ = request.response_tx.send(Err(error.clone()));
        }
    }

    fn mark_heartbeat_sent(&self, request_id: u64) {
        let now = Instant::now();
        let mut heartbeat = self
            .heartbeat_debug
            .lock()
            .expect("heartbeat debug state poisoned");
        heartbeat.last_sent_at = Some(now);
        heartbeat.deadline = Some(now + CONN_HEARTBEAT_TIMEOUT);
        heartbeat.request_id = Some(request_id);
        heartbeat.waiting = true;
    }

    fn mark_heartbeat_response(&self) {
        let mut heartbeat = self
            .heartbeat_debug
            .lock()
            .expect("heartbeat debug state poisoned");
        heartbeat.last_response_at = Some(Instant::now());
        heartbeat.deadline = None;
        heartbeat.waiting = false;
    }

    fn mark_receive_wait(&self) {
        let mut receive = self
            .receive_debug
            .lock()
            .expect("receive debug state poisoned");
        receive.phase = "recv_payload".to_string();
        receive.phase_since = Some(Instant::now());
        receive.op_code = None;
        receive.request_id = None;
    }

    fn mark_receive_dispatch(&self, payload: &[u8]) {
        let header = parse_header(payload).ok();
        let mut receive = self
            .receive_debug
            .lock()
            .expect("receive debug state poisoned");
        receive.phase = "dispatch_response".to_string();
        receive.phase_since = Some(Instant::now());
        receive.op_code = header.map(|header| header.op_code);
        receive.request_id = header.map(|header| header.request_id);
    }

    fn clear_receive_dispatch(&self) {
        let mut receive = self
            .receive_debug
            .lock()
            .expect("receive debug state poisoned");
        receive.phase = "idle".to_string();
        receive.phase_since = Some(Instant::now());
        receive.op_code = None;
        receive.request_id = None;
    }
}

fn request_io_offset(op_code: &ClientOperationCode, payload: &[u8]) -> Option<u64> {
    if !matches!(
        op_code,
        ClientOperationCode::ReadAt | ClientOperationCode::WriteAt
    ) || payload.len() < 32
    {
        return None;
    }
    Some(u64::from_be_bytes(payload[24..32].try_into().ok()?))
}

fn request_io_length(op_code: &ClientOperationCode, payload: &[u8]) -> Option<u32> {
    if !matches!(
        op_code,
        ClientOperationCode::ReadAt | ClientOperationCode::WriteAt
    ) || payload.len() < 36
    {
        return None;
    }
    Some(u32::from_be_bytes(payload[32..36].try_into().ok()?))
}

fn build_tls_client_config() -> Result<ClientConfig, NetworkClientError> {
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

fn complete_tls_handshake(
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

fn tls_handshake_timeout_error() -> NetworkClientError {
    NetworkClientError::Transport("tls-handshake-timeout".to_string())
}

fn is_notice_payload(payload: &[u8]) -> bool {
    parse_header(payload)
        .map(|header| header.is_notice())
        .unwrap_or(false)
}

fn map_transport_error(error: TransportError) -> NetworkClientError {
    match error {
        TransportError::AlreadyConnected => NetworkClientError::AlreadyConnected,
        TransportError::ConnectionClosed | TransportError::NotConnected => {
            NetworkClientError::SessionUnavailable
        }
        other => NetworkClientError::Transport(other.to_string()),
    }
}

fn map_hello_error(error: HelloError) -> NetworkClientError {
    match error {
        HelloError::Timeout => NetworkClientError::SessionUnavailable,
        other => NetworkClientError::Transport(other.to_string()),
    }
}

#[cfg(test)]
#[path = "gateway_connection_test.rs"]
mod tests;
