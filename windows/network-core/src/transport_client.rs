use std::collections::VecDeque;
use std::error::Error;
use std::fmt;
use std::io;
use std::net::Shutdown;
use std::net::TcpStream;
use std::net::ToSocketAddrs;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::TryLockError;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU8;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::sync::mpsc;
use std::sync::mpsc::Receiver;
use std::sync::mpsc::Sender;
use std::time::Duration;
use std::time::Instant;

use mio::Waker;
use rustls::ClientConnection;

use super::protocol_client::ClientOperationCode;
use super::protocol_client::FLAG_NOTICE;
use super::protocol_client::FLAG_RESPONSE;
use super::protocol_client::parse_header;
use crate::diagnostics::TransportDiagnosticSnapshot;
use crate::diagnostics::elapsed_micros;
use crate::diagnostics::monotonic_micros;

mod capacity;
mod frames;
mod io_driver;
mod writer;

#[cfg(test)]
mod tests;

pub use self::frames::read_frame_into;
use self::frames::validate_payload_size;
pub use self::frames::write_frame;

pub const FRAME_HEADER_BYTES: usize = 2;
pub const MIN_FRAME_PAYLOAD_BYTES: usize = 1;
// The actual payload bytes carried by one framed transport packet.
pub const MAX_FRAME_PAYLOAD_BYTES: usize = 65_536;
const OUTBOUND_QUEUE_CAPACITY: usize = 64;
const URGENT_QUEUE_CAPACITY: usize = 16;
const HEARTBEAT_QUEUE_CAPACITY: usize = 4;
const TCP_CONNECT_TIMEOUT: Duration = Duration::from_secs(5);
const URGENT_ENQUEUE_TIMEOUT: Duration = Duration::from_secs(5);

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TransportEndpoint {
    address: String,
}

impl TransportEndpoint {
    pub fn new(address: impl Into<String>) -> Self {
        Self {
            address: address.into(),
        }
    }

    pub fn address(&self) -> &str {
        self.address.as_str()
    }

    fn validate(&self) -> Result<(), TransportError> {
        if self.address.trim().is_empty() {
            return Err(TransportError::InvalidEndpoint);
        }
        Ok(())
    }
}

#[derive(Debug)]
pub struct TransportClient {
    endpoint: TransportEndpoint,
    state: Arc<Mutex<TransportState>>,
    last_disconnect_snapshot: Arc<Mutex<Option<TransportDiagnosticSnapshot>>>,
}

#[derive(Debug)]
enum TransportState {
    Disconnected,
    Connected(Arc<ConnectedTransport>),
}

#[derive(Debug)]
struct ConnectedTransport {
    shutdown_stream: Arc<TcpStream>,
    outgoing: Arc<WriterQueues>,
    incoming_rx: Mutex<Receiver<InboundEvent>>,
    diagnostics: Arc<TransportRuntimeDiagnostics>,
}

type InboundEvent = Result<Vec<u8>, TransportError>;

#[derive(Debug)]
struct WriterQueues {
    state: Mutex<WriterQueueState>,
    ready: Condvar,
    wake: QueueWake,
}

#[derive(Debug)]
enum QueueWake {
    Driver(Arc<Waker>),
    #[cfg(test)]
    Test,
}

#[derive(Debug, Default)]
struct WriterQueueState {
    heartbeat: VecDeque<QueuedFrame>,
    urgent: VecDeque<QueuedFrame>,
    normal: VecDeque<QueuedFrame>,
    paused_sessions: std::collections::HashSet<u64>,
    closed: bool,
}

#[derive(Debug)]
struct QueuedFrame {
    payload: Vec<u8>,
    enqueued_micros: u64,
    completion: Option<Sender<()>>,
    session_id: u64,
    raw_len: u32,
    version: u16,
}

#[derive(Debug)]
struct DequeuedFrame {
    payload: Vec<u8>,
    enqueued_micros: u64,
    priority: QueuePriority,
    completion: Option<Sender<()>>,
}

#[derive(Debug, Default)]
struct TransportRuntimeDiagnostics {
    current_frame_priority: AtomicU8,
    current_frame_length: AtomicU64,
    current_frame_sent: AtomicU64,
    current_frame_enqueued_micros: AtomicU64,
    tls_output_pending: AtomicBool,
    bandwidth_kbps: AtomicU64,
    capacity_kbps: AtomicU64,
    decoder_buffered_bytes: AtomicU64,
    inbound_pending: AtomicU64,
    driver_state: AtomicU8,
    last_read_progress_micros: AtomicU64,
    last_write_progress_micros: AtomicU64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum QueuePriority {
    Urgent,
    Normal,
    Heartbeat,
}

#[derive(Debug)]
pub enum TransportError {
    InvalidEndpoint,
    AlreadyConnected,
    NotConnected,
    ConnectionClosed,
    QueueTimeout,
    BufferTooSmall { provided: usize, required: usize },
    PayloadOutOfRange { size: usize },
    InvalidUrgentPayload { reason: String },
    Io(io::Error),
}

impl fmt::Display for TransportError {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidEndpoint => formatter.write_str("invalid-endpoint"),
            Self::AlreadyConnected => formatter.write_str("already-connected"),
            Self::NotConnected => formatter.write_str("not-connected"),
            Self::ConnectionClosed => formatter.write_str("connection-closed"),
            Self::QueueTimeout => formatter.write_str("outbound-queue-timeout"),
            Self::BufferTooSmall { provided, required } => {
                write!(
                    formatter,
                    "frame-buffer-too-small: provided={}, required={}",
                    provided, required
                )
            }
            Self::PayloadOutOfRange { size } => write!(formatter, "payload-out-of-range: {}", size),
            Self::InvalidUrgentPayload { reason } => {
                write!(formatter, "invalid-urgent-payload: {}", reason)
            }
            Self::Io(error) => write!(formatter, "transport-io: {}", error),
        }
    }
}

impl Error for TransportError {
    fn source(&self) -> Option<&(dyn Error + 'static)> {
        match self {
            Self::Io(error) => Some(error),
            _ => None,
        }
    }
}

impl TransportClient {
    pub fn new(endpoint: TransportEndpoint) -> Self {
        Self {
            endpoint,
            state: Arc::new(Mutex::new(TransportState::Disconnected)),
            last_disconnect_snapshot: Arc::new(Mutex::new(None)),
        }
    }

    #[cfg_attr(not(test), allow(dead_code))]
    pub fn connect(&self) -> Result<(), TransportError> {
        let stream = self.open_stream()?;
        self.connect_with_stream(stream)
    }

    pub fn open_stream(&self) -> Result<TcpStream, TransportError> {
        self.endpoint.validate()?;

        let state = self.state.lock().expect("transport state poisoned");
        if matches!(&*state, TransportState::Connected(_)) {
            return Err(TransportError::AlreadyConnected);
        }
        drop(state);

        let stream = connect_with_timeout(self.endpoint.address(), TCP_CONNECT_TIMEOUT)?;
        stream.set_nodelay(true).map_err(TransportError::Io)?;
        Ok(stream)
    }

    pub fn connect_with_stream(&self, stream: TcpStream) -> Result<(), TransportError> {
        stream.set_nodelay(true).map_err(TransportError::Io)?;
        configure_stream_for_transport(&stream)?;
        let shutdown_stream = stream.try_clone().map_err(TransportError::Io)?;
        self.connect_with_io(stream, None, shutdown_stream)
    }

    pub(crate) fn connect_with_tls_stream(
        &self,
        tls_connection: ClientConnection,
        stream: TcpStream,
    ) -> Result<(), TransportError> {
        stream.set_nodelay(true).map_err(TransportError::Io)?;
        configure_stream_for_transport(&stream)?;
        let shutdown_stream = stream.try_clone().map_err(TransportError::Io)?;
        self.connect_with_io(stream, Some(tls_connection), shutdown_stream)
    }

    fn connect_with_io(
        &self,
        stream: TcpStream,
        tls_connection: Option<ClientConnection>,
        shutdown_stream: TcpStream,
    ) -> Result<(), TransportError> {
        let mut state = self.state.lock().expect("transport state poisoned");
        if matches!(&*state, TransportState::Connected(_)) {
            return Err(TransportError::AlreadyConnected);
        }
        let (incoming_tx, incoming_rx) = mpsc::channel();
        let capacity_stream = stream.try_clone().map_err(TransportError::Io)?;
        let (outgoing, diagnostics) = io_driver::spawn(stream, tls_connection, incoming_tx)?;
        capacity::spawn_sampler(capacity_stream, Arc::downgrade(&diagnostics));

        *self
            .last_disconnect_snapshot
            .lock()
            .expect("transport diagnostic snapshot poisoned") = None;

        *state = TransportState::Connected(Arc::new(ConnectedTransport {
            shutdown_stream: Arc::new(shutdown_stream),
            outgoing,
            incoming_rx: Mutex::new(incoming_rx),
            diagnostics,
        }));
        Ok(())
    }

    pub fn is_connected(&self) -> bool {
        matches!(
            &*self.state.lock().expect("transport state poisoned"),
            TransportState::Connected(_)
        )
    }

    pub fn send_payload(&self, payload: Vec<u8>) -> Result<(), TransportError> {
        validate_payload_size(payload.len())?;
        self.enqueue_payload(QueuePriority::Normal, payload)
    }

    /// 数据面请求带上原始长度和编码版本；暂停重协商时队列里的帧要解回 raw。
    pub fn send_data_payload(
        &self,
        payload: Vec<u8>,
        raw_len: u32,
        version: u16,
    ) -> Result<(), TransportError> {
        validate_payload_size(payload.len())?;
        let connected = self.connected_state()?;
        connected
            .outgoing
            .enqueue_data(payload, raw_len, version)
            .map_err(|error| {
                if matches!(error, TransportError::ConnectionClosed) {
                    self.mark_disconnected();
                }
                error
            })
    }

    pub fn set_session_paused(&self, session_id: u64, paused: bool) -> Result<(), TransportError> {
        self.connected_state()?
            .outgoing
            .set_session_paused(session_id, paused);
        Ok(())
    }

    pub fn rewrite_session_normal_frames(&self, session_id: u64) -> Result<usize, TransportError> {
        Ok(self
            .connected_state()?
            .outgoing
            .rewrite_session_normal_frames(session_id))
    }

    pub fn send_urgent_control(&self, payload: Vec<u8>) -> Result<(), TransportError> {
        validate_payload_size(payload.len())?;
        validate_urgent_control_payload(&payload)?;
        let priority = if is_heartbeat_control_payload(&payload) {
            QueuePriority::Heartbeat
        } else {
            QueuePriority::Urgent
        };
        self.enqueue_payload_with_timeout(priority, payload, URGENT_ENQUEUE_TIMEOUT)
    }

    pub(crate) fn send_urgent_control_and_wait(
        &self,
        payload: Vec<u8>,
        timeout: Duration,
    ) -> Result<(), TransportError> {
        validate_payload_size(payload.len())?;
        validate_urgent_control_payload(&payload)?;
        let priority = if is_heartbeat_control_payload(&payload) {
            QueuePriority::Heartbeat
        } else {
            QueuePriority::Urgent
        };
        let connected = self.connected_state()?;
        let (completion_tx, completion_rx) = mpsc::channel();
        let deadline = Instant::now() + timeout;
        connected
            .outgoing
            .enqueue_until(priority, payload, Some(deadline), Some(completion_tx))?;
        let remaining = deadline.saturating_duration_since(Instant::now());
        if remaining.is_zero() {
            return Err(TransportError::QueueTimeout);
        }
        completion_rx
            .recv_timeout(remaining)
            .map_err(|_| TransportError::QueueTimeout)
    }

    pub fn recv_payload(&self) -> Result<Vec<u8>, TransportError> {
        let connected = self.connected_state()?;
        let receiver = connected
            .incoming_rx
            .lock()
            .expect("transport incoming receiver poisoned");

        match receiver.recv() {
            Ok(Ok(payload)) => {
                decrement_saturating(&connected.diagnostics.inbound_pending);
                Ok(payload)
            }
            Ok(Err(error)) => {
                decrement_saturating(&connected.diagnostics.inbound_pending);
                self.mark_disconnected();
                Err(error)
            }
            Err(_) => {
                self.mark_disconnected();
                Err(TransportError::ConnectionClosed)
            }
        }
    }

    pub fn close(&self) -> Result<(), TransportError> {
        let connected = {
            let mut state = self.state.lock().expect("transport state poisoned");
            match std::mem::replace(&mut *state, TransportState::Disconnected) {
                TransportState::Disconnected => return Ok(()),
                TransportState::Connected(connected) => connected,
            }
        };

        connected.outgoing.close();
        match connected.shutdown_stream.shutdown(Shutdown::Both) {
            Ok(()) => Ok(()),
            Err(error) if error.kind() == io::ErrorKind::NotConnected => Ok(()),
            Err(error) => Err(TransportError::Io(error)),
        }
    }

    fn connected_state(&self) -> Result<Arc<ConnectedTransport>, TransportError> {
        let state = self.state.lock().expect("transport state poisoned");
        match &*state {
            TransportState::Disconnected => Err(TransportError::NotConnected),
            TransportState::Connected(connected) => Ok(Arc::clone(connected)),
        }
    }

    fn mark_disconnected(&self) {
        let snapshot = {
            let mut state = self.state.lock().expect("transport state poisoned");
            let snapshot = match &*state {
                TransportState::Connected(connected) => connected.try_diagnostic_snapshot(true),
                TransportState::Disconnected => None,
            };
            *state = TransportState::Disconnected;
            snapshot
        };
        if let Some(snapshot) = snapshot {
            *self
                .last_disconnect_snapshot
                .lock()
                .expect("transport diagnostic snapshot poisoned") = Some(snapshot);
        }
    }

    pub fn try_diagnostic_snapshot(&self) -> Option<TransportDiagnosticSnapshot> {
        let connected = match self.state.try_lock() {
            Ok(state) => match &*state {
                TransportState::Connected(connected) => Some(Arc::clone(connected)),
                TransportState::Disconnected => None,
            },
            Err(TryLockError::WouldBlock) => return None,
            Err(TryLockError::Poisoned(error)) => match &*error.into_inner() {
                TransportState::Connected(connected) => Some(Arc::clone(connected)),
                TransportState::Disconnected => None,
            },
        };
        if let Some(connected) = connected {
            return connected.try_diagnostic_snapshot(true);
        }
        match self.last_disconnect_snapshot.try_lock() {
            Ok(snapshot) => *snapshot,
            Err(TryLockError::WouldBlock) => None,
            Err(TryLockError::Poisoned(error)) => *error.into_inner(),
        }
    }

    fn enqueue_payload(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
    ) -> Result<(), TransportError> {
        let connected = self.connected_state()?;
        connected
            .outgoing
            .enqueue(priority, payload)
            .map_err(|error| {
                if matches!(error, TransportError::ConnectionClosed) {
                    self.mark_disconnected();
                }
                error
            })
    }

    fn enqueue_payload_with_timeout(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
        timeout: Duration,
    ) -> Result<(), TransportError> {
        let connected = self.connected_state()?;
        connected
            .outgoing
            .enqueue_with_timeout(priority, payload, timeout)
            .map_err(|error| {
                if matches!(error, TransportError::ConnectionClosed) {
                    self.mark_disconnected();
                }
                error
            })
    }
}

pub(crate) fn configure_stream_for_transport(stream: &TcpStream) -> Result<(), TransportError> {
    stream.set_read_timeout(None).map_err(TransportError::Io)?;
    stream.set_write_timeout(None).map_err(TransportError::Io)?;
    stream.set_nonblocking(true).map_err(TransportError::Io)
}

impl Drop for TransportClient {
    fn drop(&mut self) {
        let _ = self.close();
    }
}

impl ConnectedTransport {
    fn try_diagnostic_snapshot(&self, connected: bool) -> Option<TransportDiagnosticSnapshot> {
        let now = monotonic_micros();
        let mut snapshot = self.diagnostics.snapshot(now, connected);
        self.outgoing.try_diagnostic_snapshot(&mut snapshot);
        Some(snapshot)
    }
}

impl TransportRuntimeDiagnostics {
    fn snapshot(&self, now: u64, connected: bool) -> TransportDiagnosticSnapshot {
        TransportDiagnosticSnapshot {
            captured_micros: now,
            connected,
            current_frame_priority: self.current_frame_priority.load(Ordering::Acquire),
            current_frame_length: self.current_frame_length.load(Ordering::Acquire),
            current_frame_sent: self.current_frame_sent.load(Ordering::Acquire),
            current_frame_age_micros: elapsed_micros(
                now,
                self.current_frame_enqueued_micros.load(Ordering::Acquire),
            ),
            tls_output_pending: self.tls_output_pending.load(Ordering::Acquire),
            bandwidth_kbps: self.bandwidth_kbps.load(Ordering::Acquire),
            capacity_kbps: self.capacity_kbps.load(Ordering::Acquire),
            decoder_buffered_bytes: self.decoder_buffered_bytes.load(Ordering::Acquire),
            inbound_pending: self.inbound_pending.load(Ordering::Acquire),
            driver_state: self.driver_state.load(Ordering::Acquire),
            last_read_progress_age_micros: elapsed_micros(
                now,
                self.last_read_progress_micros.load(Ordering::Acquire),
            ),
            last_write_progress_age_micros: elapsed_micros(
                now,
                self.last_write_progress_micros.load(Ordering::Acquire),
            ),
            ..TransportDiagnosticSnapshot::default()
        }
    }
}

fn saturating_u32(value: usize) -> u32 {
    u32::try_from(value).unwrap_or(u32::MAX)
}

fn decrement_saturating(value: &AtomicU64) {
    let _ = value.fetch_update(Ordering::AcqRel, Ordering::Acquire, |current| {
        Some(current.saturating_sub(1))
    });
}

fn validate_urgent_control_payload(payload: &[u8]) -> Result<(), TransportError> {
    let header = parse_header(payload).map_err(|error| TransportError::InvalidUrgentPayload {
        reason: error.to_string(),
    })?;
    if is_urgent_control_header(header.op_code, header.flags) {
        return Ok(());
    }

    Err(TransportError::InvalidUrgentPayload {
        reason: format!(
            "op_code={:?} flags={} is not an urgent control frame",
            header.op_code, header.flags
        ),
    })
}

fn is_heartbeat_control_payload(payload: &[u8]) -> bool {
    let Ok(header) = parse_header(payload) else {
        return false;
    };
    matches!(header.op_code, ClientOperationCode::ConnHeartbeat)
        && (header.flags == 0 || header.flags == FLAG_RESPONSE)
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
        | ClientOperationCode::ConnHeartbeat => flags == 0 || flags == FLAG_RESPONSE,
        ClientOperationCode::SessionCloseNotice => flags == FLAG_NOTICE,
        ClientOperationCode::SessionDataChangedNotice
        | ClientOperationCode::ReadAt
        | ClientOperationCode::WriteAt => false,
    }
}

fn connect_with_timeout(address: &str, timeout: Duration) -> Result<TcpStream, TransportError> {
    let resolved = address.to_socket_addrs().map_err(TransportError::Io)?;
    let mut candidates = resolved.peekable();
    if candidates.peek().is_none() {
        return Err(TransportError::Io(io::Error::new(
            io::ErrorKind::InvalidInput,
            "address resolution returned no endpoints",
        )));
    }

    let mut last_error = None;
    for endpoint in candidates {
        match TcpStream::connect_timeout(&endpoint, timeout) {
            Ok(stream) => return Ok(stream),
            Err(error) => last_error = Some((endpoint, error)),
        }
    }

    let (endpoint, error) = last_error.expect("resolved endpoint list should not be empty");
    Err(TransportError::Io(io::Error::new(
        error.kind(),
        format!("connect timeout/failed for {}: {}", endpoint, error),
    )))
}

fn map_io_error_for_read(error: io::Error) -> TransportError {
    if matches!(
        error.kind(),
        io::ErrorKind::UnexpectedEof
            | io::ErrorKind::ConnectionAborted
            | io::ErrorKind::ConnectionReset
            | io::ErrorKind::BrokenPipe
            | io::ErrorKind::NotConnected
    ) {
        return TransportError::ConnectionClosed;
    }
    TransportError::Io(error)
}

fn map_io_error_for_write(error: io::Error) -> TransportError {
    if matches!(
        error.kind(),
        io::ErrorKind::ConnectionAborted
            | io::ErrorKind::ConnectionReset
            | io::ErrorKind::BrokenPipe
            | io::ErrorKind::NotConnected
    ) {
        return TransportError::ConnectionClosed;
    }
    TransportError::Io(error)
}
