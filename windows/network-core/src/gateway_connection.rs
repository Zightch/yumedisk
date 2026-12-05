use std::collections::HashMap;
use std::collections::HashSet;
use std::fmt;
use std::net::TcpStream;
use std::panic::AssertUnwindSafe;
use std::panic::catch_unwind;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::TryLockError;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU32;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::sync::mpsc;
use std::sync::mpsc::Receiver;
use std::sync::mpsc::RecvTimeoutError;
use std::thread;
use std::time::Duration;
use std::time::Instant;

use rustls::ClientConfig;
use rustls::ClientConnection;
use rustls::RootCertStore;
use rustls::StreamOwned;
use rustls::pki_types::ServerName;

use super::error::NetworkClientError;
use super::hello_client::HelloError;
use super::hello_client::perform_client_hello_over_stream;
use super::hello_client::perform_client_hello_with_timeout;
use super::protocol_client::ClientOperationCode;
use super::protocol_client::ConnHeartbeatRequest;
use super::protocol_client::ConnHeartbeatResponse;
use super::protocol_client::HEADER_SIZE;
use super::protocol_client::ProtocolClientError;
use super::protocol_client::SessionCloseNotice;
use super::protocol_client::SessionDataChangedNotice;
use super::protocol_client::parse_header;
use super::protocol_client::parse_request_header;
use super::server_url::ServerUrl;
use super::transport_client::TransportClient;
use super::transport_client::TransportEndpoint;
use super::transport_client::TransportError;

mod loops;
mod outbound;
mod session;
mod support;

use self::outbound::OutboundQueues;
use self::outbound::QueuePriority;
use self::support::BootstrapBudget;
use self::support::build_tls_client_config;
use self::support::complete_tls_handshake;
use self::support::decrement_saturating;
use self::support::fill_lifecycle_snapshot;
use self::support::fill_pending_snapshot;
use self::support::is_heartbeat_control_payload;
use self::support::map_hello_error;
use self::support::map_transport_error;
use self::support::request_range;
use self::support::tls_handshake_timeout_error;
use self::support::validate_urgent_control_payload;
use crate::transport_client::Outbound;

const SESSION_CLOSE_FLUSH_TIMEOUT: Duration = Duration::from_secs(1);
use crate::diagnostics::GatewayConnectionDiagnosticSnapshot;
use crate::diagnostics::NetworkDisconnectDiagnostic;
use crate::diagnostics::elapsed_micros;
use crate::diagnostics::error_kind;
use crate::diagnostics::monotonic_micros;
use crate::diagnostics::remaining_micros;

#[cfg(not(test))]
const CONN_HEARTBEAT_INTERVAL: Duration = Duration::from_secs(5);
#[cfg(test)]
const CONN_HEARTBEAT_INTERVAL: Duration = Duration::from_millis(50);

#[cfg(not(test))]
const CONN_HEARTBEAT_TIMEOUT: Duration = Duration::from_secs(5);
#[cfg(test)]
const CONN_HEARTBEAT_TIMEOUT: Duration = Duration::from_millis(150);

const BOOTSTRAP_TIMEOUT: Duration = Duration::from_secs(5);
const CONTROL_REQUEST_TIMEOUT: Duration = Duration::from_secs(5);
const NOTICE_QUEUE_CAPACITY: usize = 32;
const URGENT_ENQUEUE_TIMEOUT: Duration = Duration::from_secs(5);

type DisconnectHandler = Arc<dyn Fn() + Send + Sync>;
type DisconnectErrorHandler = Arc<dyn Fn(NetworkClientError) + Send + Sync>;
type DisconnectObserver = Arc<dyn Fn(NetworkDisconnectDiagnostic) + Send + Sync>;
type SessionNoticeHandler = Arc<dyn Fn(SessionCloseNotice) + Send + Sync>;
type SessionDataChangedHandler = Arc<dyn Fn(SessionDataChangedNotice) + Send + Sync>;

fn hello_timeout_error() -> NetworkClientError {
    map_hello_error(HelloError::Timeout)
}

// GatewayConnection is the business-level connection that multiplexes requests,
// responses, and notices on top of one framed transport session.
pub struct GatewayConnection {
    server_url: ServerUrl,
    transport: TransportClient,
    outbound: Arc<OutboundQueues>,
    next_request_id: AtomicU64,
    pending_requests: Mutex<HashMap<u64, PendingRequest>>,
    disconnect_handler: Mutex<Option<DisconnectHandler>>,
    disconnect_handlers: Mutex<Vec<DisconnectHandler>>,
    disconnect_error_handlers: Mutex<Vec<DisconnectErrorHandler>>,
    disconnect_observer: Mutex<Option<DisconnectObserver>>,
    session_notice_handler: Mutex<Option<SessionNoticeHandler>>,
    session_data_changed_handler: Mutex<Option<SessionDataChangedHandler>>,
    lifecycle: Mutex<ConnectionLifecycle>,
    receive_loop_started: AtomicBool,
    heartbeat_loop_started: AtomicBool,
    disconnect_started: AtomicBool,
    notice_queue_depth: AtomicU32,
    notice_handler_in_flight: AtomicU32,
    response_handler_in_flight: AtomicU32,
    heartbeat_request_id: AtomicU64,
    heartbeat_sent_micros: AtomicU64,
    heartbeat_deadline_micros: AtomicU64,
    last_heartbeat_response_micros: AtomicU64,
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
    offset: u64,
    length: u64,
    submitted_micros: u64,
    response_tx: mpsc::SyncSender<Result<Vec<u8>, NetworkClientError>>,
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
    session_compact_versions: HashMap<u64, u16>,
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
        let endpoint = TransportEndpoint::new(server_url.address().to_string());
        Arc::new(Self {
            transport: TransportClient::new(endpoint),
            outbound: Arc::new(OutboundQueues::new()),
            server_url,
            next_request_id: AtomicU64::new(1),
            pending_requests: Mutex::new(HashMap::new()),
            disconnect_handler: Mutex::new(None),
            disconnect_handlers: Mutex::new(Vec::new()),
            disconnect_error_handlers: Mutex::new(Vec::new()),
            disconnect_observer: Mutex::new(None),
            session_notice_handler: Mutex::new(None),
            session_data_changed_handler: Mutex::new(None),
            lifecycle: Mutex::new(ConnectionLifecycle::default()),
            receive_loop_started: AtomicBool::new(false),
            heartbeat_loop_started: AtomicBool::new(false),
            disconnect_started: AtomicBool::new(false),
            notice_queue_depth: AtomicU32::new(0),
            notice_handler_in_flight: AtomicU32::new(0),
            response_handler_in_flight: AtomicU32::new(0),
            heartbeat_request_id: AtomicU64::new(0),
            heartbeat_sent_micros: AtomicU64::new(0),
            heartbeat_deadline_micros: AtomicU64::new(0),
            last_heartbeat_response_micros: AtomicU64::new(0),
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
        self.connect_with_bootstrap_timeout(BOOTSTRAP_TIMEOUT)
    }

    fn connect_with_bootstrap_timeout(
        self: &Arc<Self>,
        bootstrap_timeout: Duration,
    ) -> Result<(), NetworkClientError> {
        let budget = BootstrapBudget::new(bootstrap_timeout);
        let mut stream = self.transport.open_stream().map_err(map_transport_error)?;
        if self.server_url.tls_enabled() {
            let server_name = self.server_url.server_name();
            let tls_config = build_tls_client_config()?;
            let server_name = ServerName::try_from(server_name.to_owned()).map_err(|error| {
                NetworkClientError::Transport(format!("tls-server-name: {error}"))
            })?;
            let mut tls_connection = ClientConnection::new(Arc::new(tls_config), server_name)
                .map_err(|error| NetworkClientError::Transport(format!("tls-config: {error}")))?;
            budget.run(tls_handshake_timeout_error, |remaining| {
                complete_tls_handshake(&mut tls_connection, &mut stream, remaining)
            })?;
            let mut tls_stream = StreamOwned::new(tls_connection, stream);
            let hello_timeout = budget.remaining(hello_timeout_error)?;
            tls_stream
                .sock
                .set_read_timeout(Some(hello_timeout))
                .and_then(|_| tls_stream.sock.set_write_timeout(Some(hello_timeout)))
                .map_err(|error| NetworkClientError::Transport(error.to_string()))?;
            if let Err(error) = perform_client_hello_over_stream(&mut tls_stream) {
                return Err(map_hello_error(error));
            }
            let (tls_connection, stream) = tls_stream.into_parts();
            self.transport
                .connect_with_tls_stream(
                    tls_connection,
                    stream,
                    Arc::clone(&self.outbound) as Arc<dyn Outbound>,
                )
                .map_err(map_transport_error)?;
        } else {
            if let Err(error) = budget.run(hello_timeout_error, |remaining| {
                perform_client_hello_with_timeout(&mut stream, remaining).map_err(map_hello_error)
            }) {
                let _ = stream.shutdown(std::net::Shutdown::Both);
                return Err(error);
            }
            self.transport
                .connect_with_stream(stream, Arc::clone(&self.outbound) as Arc<dyn Outbound>)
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

    pub fn add_disconnect_handler(&self, handler: Arc<dyn Fn() + Send + Sync>) {
        self.disconnect_handlers
            .lock()
            .expect("disconnect_handlers poisoned")
            .push(handler);
    }

    pub(crate) fn add_disconnect_error_handler(&self, handler: DisconnectErrorHandler) {
        self.disconnect_error_handlers
            .lock()
            .expect("disconnect_error_handlers poisoned")
            .push(handler);
    }

    pub fn set_disconnect_observer(
        &self,
        observer: Option<Arc<dyn Fn(NetworkDisconnectDiagnostic) + Send + Sync>>,
    ) {
        *self
            .disconnect_observer
            .lock()
            .expect("disconnect_observer poisoned") = observer;
    }

    /// 当前连接的链路信号（Gbps）：窗口化已交付速率。它是选列的唯一来源，
    /// 没有样本时返回 None，静态表走最小最大兜底列。
    pub(crate) fn bandwidth_gbps(&self) -> Option<f64> {
        let snapshot = self.transport.try_diagnostic_snapshot()?;
        if snapshot.capacity_kbps == 0 {
            return None;
        }
        Some(snapshot.capacity_kbps as f64 / 1_000_000.0)
    }

    pub fn try_diagnostic_snapshot(&self) -> GatewayConnectionDiagnosticSnapshot {
        let now = monotonic_micros();
        let mut snapshot = GatewayConnectionDiagnosticSnapshot {
            captured_micros: now,
            notice_queue_depth: self.notice_queue_depth.load(Ordering::Acquire),
            notice_handler_in_flight: self.notice_handler_in_flight.load(Ordering::Acquire),
            response_handler_in_flight: self.response_handler_in_flight.load(Ordering::Acquire),
            heartbeat_request_id: self.heartbeat_request_id.load(Ordering::Acquire),
            heartbeat_sent_age_micros: elapsed_micros(
                now,
                self.heartbeat_sent_micros.load(Ordering::Acquire),
            ),
            heartbeat_deadline_remaining_micros: remaining_micros(
                now,
                self.heartbeat_deadline_micros.load(Ordering::Acquire),
            ),
            last_heartbeat_response_age_micros: elapsed_micros(
                now,
                self.last_heartbeat_response_micros.load(Ordering::Acquire),
            ),
            transport: self.transport.try_diagnostic_snapshot(),
            ..GatewayConnectionDiagnosticSnapshot::default()
        };
        if let Some(transport) = snapshot.transport.as_mut() {
            self.outbound.fill_diagnostics(transport);
        }
        snapshot.connected = snapshot
            .transport
            .as_ref()
            .is_some_and(|transport| transport.connected);

        match self.pending_requests.try_lock() {
            Ok(pending) => fill_pending_snapshot(&mut snapshot, &pending, now),
            Err(TryLockError::WouldBlock) => {}
            Err(TryLockError::Poisoned(error)) => {
                fill_pending_snapshot(&mut snapshot, &error.into_inner(), now)
            }
        }
        match self.lifecycle.try_lock() {
            Ok(lifecycle) => fill_lifecycle_snapshot(&mut snapshot, &lifecycle),
            Err(TryLockError::WouldBlock) => {}
            Err(TryLockError::Poisoned(error)) => {
                fill_lifecycle_snapshot(&mut snapshot, &error.into_inner())
            }
        }
        snapshot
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

    fn send_request_with_priority(
        &self,
        payload: Vec<u8>,
        urgent: bool,
    ) -> Result<GatewayResponseFuture, NetworkClientError> {
        let header = parse_request_header(&payload).map_err(NetworkClientError::Protocol)?;
        let (offset, length) = request_range(header.op_code, &payload);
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
                    offset,
                    length,
                    submitted_micros: monotonic_micros(),
                    response_tx,
                },
            );
        }

        let send_result = if urgent {
            validate_urgent_control_payload(&payload).map_err(NetworkClientError::Protocol)?;
            let priority = if is_heartbeat_control_payload(&payload) {
                QueuePriority::Heartbeat
            } else {
                QueuePriority::Urgent
            };
            self.outbound
                .enqueue_with_timeout(priority, payload, URGENT_ENQUEUE_TIMEOUT)
        } else {
            let raw_len = if header.op_code == ClientOperationCode::WriteAt
                && payload.len() >= HEADER_SIZE + 13
            {
                u32::from_be_bytes(
                    payload[HEADER_SIZE + 8..HEADER_SIZE + 12]
                        .try_into()
                        .expect("write length bytes"),
                )
            } else {
                0
            };
            let version = self
                .session_compact_version(header.session_id)
                .unwrap_or(compact::VERSION_RAW);
            self.outbound.enqueue_data(payload, raw_len, version)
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

    pub(crate) fn set_session_paused(
        &self,
        session_id: u64,
        paused: bool,
    ) -> Result<(), NetworkClientError> {
        self.outbound.set_session_paused(session_id, paused);
        Ok(())
    }

    pub(crate) fn rewrite_session_normal_frames(
        &self,
        session_id: u64,
    ) -> Result<usize, NetworkClientError> {
        Ok(self.outbound.rewrite_session_normal_frames(session_id))
    }

    fn send_urgent_control_and_wait(
        &self,
        payload: Vec<u8>,
        timeout: Duration,
    ) -> Result<(), NetworkClientError> {
        validate_urgent_control_payload(&payload).map_err(NetworkClientError::Protocol)?;
        let priority = if is_heartbeat_control_payload(&payload) {
            QueuePriority::Heartbeat
        } else {
            QueuePriority::Urgent
        };
        let (completion_tx, completion_rx) = mpsc::channel();
        let deadline = Instant::now() + timeout;
        self.outbound
            .enqueue_until(priority, payload, Some(deadline), Some(completion_tx))
            .map_err(map_transport_error)?;
        let remaining = deadline.saturating_duration_since(Instant::now());
        if remaining.is_zero() {
            return Err(NetworkClientError::Transport(
                "outbound-queue-timeout".to_string(),
            ));
        }
        completion_rx
            .recv_timeout(remaining)
            .map_err(|_| NetworkClientError::Transport("outbound-queue-timeout".to_string()))
    }

    pub(crate) fn send_urgent_control(&self, payload: Vec<u8>) -> Result<(), NetworkClientError> {
        validate_urgent_control_payload(&payload).map_err(NetworkClientError::Protocol)?;
        let priority = if is_heartbeat_control_payload(&payload) {
            QueuePriority::Heartbeat
        } else {
            QueuePriority::Urgent
        };
        self.outbound
            .enqueue_with_timeout(priority, payload, URGENT_ENQUEUE_TIMEOUT)
            .map_err(map_transport_error)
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
}

struct InFlightGuard<'a> {
    counter: &'a AtomicU32,
}

impl<'a> InFlightGuard<'a> {
    fn enter(counter: &'a AtomicU32) -> Self {
        counter.fetch_add(1, Ordering::AcqRel);
        Self { counter }
    }
}

impl Drop for InFlightGuard<'_> {
    fn drop(&mut self) {
        decrement_saturating(self.counter);
    }
}

#[cfg(test)]
mod tests;
