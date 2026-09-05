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
use super::transport_client::TransportClient;
use super::transport_client::TransportEndpoint;
use super::transport_client::TransportError;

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

const TLS_HANDSHAKE_TIMEOUT: Duration = Duration::from_secs(5);
const CONTROL_REQUEST_TIMEOUT: Duration = Duration::from_secs(5);
const NOTICE_QUEUE_CAPACITY: usize = 32;

type DisconnectHandler = Arc<dyn Fn() + Send + Sync>;
type DisconnectErrorHandler = Arc<dyn Fn(NetworkClientError) + Send + Sync>;
type DisconnectObserver = Arc<dyn Fn(NetworkDisconnectDiagnostic) + Send + Sync>;
type SessionNoticeHandler = Arc<dyn Fn(SessionCloseNotice) + Send + Sync>;
type SessionDataChangedHandler = Arc<dyn Fn(SessionDataChangedNotice) + Send + Sync>;

// GatewayConnection is the business-level connection that multiplexes requests,
// responses, and notices on top of one framed transport session.
pub struct GatewayConnection {
    server_url: ServerUrl,
    transport: TransportClient,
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
            let mut tls_stream = StreamOwned::new(tls_connection, stream);
            tls_stream
                .sock
                .set_read_timeout(Some(HELLO_IO_TIMEOUT))
                .and_then(|_| tls_stream.sock.set_write_timeout(Some(HELLO_IO_TIMEOUT)))
                .map_err(|error| NetworkClientError::Transport(error.to_string()))?;
            if let Err(error) = perform_client_hello_over_stream(&mut tls_stream) {
                return Err(map_hello_error(error));
            }
            let (tls_connection, stream) = tls_stream.into_parts();
            self.transport
                .connect_with_tls_stream(tls_connection, stream)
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

    pub fn send_session_close_notice(
        &self,
        notice: SessionCloseNotice,
    ) -> Result<(), NetworkClientError> {
        let payload = encode_session_close_notice(notice)?;
        self.transport
            .send_urgent_control(payload)
            .map_err(map_transport_error)
    }

    pub(crate) fn send_session_close_notice_and_wait(
        &self,
        notice: SessionCloseNotice,
    ) -> Result<(), NetworkClientError> {
        let payload = encode_session_close_notice(notice)?;
        self.transport
            .send_urgent_control_and_wait(payload, SESSION_CLOSE_FLUSH_TIMEOUT)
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
        if lifecycle.closed || lifecycle.auth_in_flight || lifecycle.open_in_flight {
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
        if lifecycle.closed || !lifecycle.auth_in_flight || lifecycle.open_in_flight {
            return Err(NetworkClientError::InvalidState("auth_finish"));
        }

        lifecycle.auth_in_flight = false;
        Ok(())
    }

    pub(crate) fn begin_session_open(&self) -> Result<(), NetworkClientError> {
        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        if lifecycle.closed || lifecycle.auth_in_flight || lifecycle.open_in_flight {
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

    pub(crate) fn try_is_session_active(&self, session_id: u64) -> Option<bool> {
        match self.lifecycle.try_lock() {
            Ok(lifecycle) => Some(lifecycle.active_sessions.contains(&session_id)),
            Err(TryLockError::WouldBlock) => None,
            Err(TryLockError::Poisoned(error)) => {
                Some(error.into_inner().active_sessions.contains(&session_id))
            }
        }
    }

    pub(crate) fn clear_session(&self, session_id: u64) {
        self.lifecycle
            .lock()
            .expect("lifecycle poisoned")
            .active_sessions
            .remove(&session_id);
    }

    pub fn discard_session(&self, session_id: u64) {
        self.clear_session(session_id);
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

    fn handle_disconnect(&self, error: NetworkClientError) {
        if self
            .disconnect_started
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            return;
        }
        let diagnostic = NetworkDisconnectDiagnostic {
            reason_kind: error_kind(&error),
            connection: self.try_diagnostic_snapshot(),
        };
        let observer = self
            .disconnect_observer
            .lock()
            .expect("disconnect_observer poisoned")
            .clone();
        if let Some(observer) = observer {
            let _ = catch_unwind(AssertUnwindSafe(|| observer(diagnostic)));
        }
        let _ = self.transport.close();
        self.fail_all_pending(error.clone());
        self.reset_lifecycle();
        let disconnect_error_handlers = self
            .disconnect_error_handlers
            .lock()
            .expect("disconnect_error_handlers poisoned")
            .clone();
        for handler in disconnect_error_handlers {
            let error = error.clone();
            let _ = catch_unwind(AssertUnwindSafe(|| handler(error)));
        }
        let disconnect_handler = self
            .disconnect_handler
            .lock()
            .expect("disconnect_handler poisoned")
            .clone();
        if let Some(handler) = disconnect_handler {
            handler();
        }
        let disconnect_handlers = self
            .disconnect_handlers
            .lock()
            .expect("disconnect_handlers poisoned")
            .clone();
        for handler in disconnect_handlers {
            handler();
        }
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
        let (notice_tx, notice_rx) = mpsc::sync_channel(NOTICE_QUEUE_CAPACITY);
        let notice_connection = Arc::clone(self);
        thread::spawn(move || {
            while let Ok(payload) = notice_rx.recv() {
                decrement_saturating(&notice_connection.notice_queue_depth);
                if !notice_connection.is_connected() {
                    return;
                }
                let _in_flight = InFlightGuard::enter(&notice_connection.notice_handler_in_flight);
                let dispatch = catch_unwind(AssertUnwindSafe(|| {
                    notice_connection.dispatch_response(payload)
                }));
                match dispatch {
                    Ok(Ok(())) => {}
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
                match connection.transport.recv_payload() {
                    Ok(payload) => {
                        if is_notice_payload(&payload) {
                            connection.notice_queue_depth.fetch_add(1, Ordering::AcqRel);
                            if notice_tx.try_send(payload).is_err() {
                                decrement_saturating(&connection.notice_queue_depth);
                                connection
                                    .handle_disconnect(NetworkClientError::SessionUnavailable);
                                return;
                            }
                        } else {
                            let _in_flight =
                                InFlightGuard::enter(&connection.response_handler_in_flight);
                            if let Err(error) = connection.dispatch_response(payload) {
                                connection.handle_disconnect(error);
                                return;
                            }
                        }
                    }
                    Err(error) => {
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
                let sent_micros = monotonic_micros();
                connection
                    .heartbeat_request_id
                    .store(request_id, Ordering::Release);
                connection
                    .heartbeat_sent_micros
                    .store(sent_micros, Ordering::Release);
                connection.heartbeat_deadline_micros.store(
                    sent_micros.saturating_add(
                        u64::try_from(CONN_HEARTBEAT_TIMEOUT.as_micros()).unwrap_or(u64::MAX),
                    ),
                    Ordering::Release,
                );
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
                connection
                    .last_heartbeat_response_micros
                    .store(monotonic_micros(), Ordering::Release);
                connection.heartbeat_request_id.store(0, Ordering::Release);
                connection.heartbeat_sent_micros.store(0, Ordering::Release);
                connection
                    .heartbeat_deadline_micros
                    .store(0, Ordering::Release);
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

        if header.op_code != pending.op_code {
            let error = NetworkClientError::Protocol(
                super::protocol_client::ProtocolClientError::UnexpectedOpCode {
                    expected: Some(pending.op_code),
                    actual: header.op_code as u8,
                },
            );
            let _ = pending.response_tx.send(Err(error));
            return Ok(());
        }

        let _ = pending.response_tx.send(Ok(payload));
        Ok(())
    }

    fn take_pending_request(&self, request_id: u64) -> Option<PendingRequest> {
        self.pending_requests
            .lock()
            .expect("pending_requests poisoned")
            .remove(&request_id)
    }

    fn fail_all_pending(&self, error: NetworkClientError) {
        let pending = {
            let mut pending = self
                .pending_requests
                .lock()
                .expect("pending_requests poisoned");
            pending.drain().map(|(_, value)| value).collect::<Vec<_>>()
        };

        for request in pending {
            let _ = request.response_tx.send(Err(error.clone()));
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

fn fill_pending_snapshot(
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

fn fill_lifecycle_snapshot(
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

fn request_range(op_code: ClientOperationCode, payload: &[u8]) -> (u64, u64) {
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

fn decrement_saturating(counter: &AtomicU32) {
    let _ = counter.fetch_update(Ordering::AcqRel, Ordering::Acquire, |current| {
        Some(current.saturating_sub(1))
    });
}

fn saturating_u32(value: usize) -> u32 {
    u32::try_from(value).unwrap_or(u32::MAX)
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

fn encode_session_close_notice(notice: SessionCloseNotice) -> Result<Vec<u8>, NetworkClientError> {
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
    Ok(payload)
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
