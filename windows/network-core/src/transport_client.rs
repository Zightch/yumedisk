use std::collections::VecDeque;
use std::error::Error;
use std::fmt;
use std::io;
use std::io::Read;
use std::io::Write;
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

mod io_driver;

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
    closed: bool,
}

#[derive(Debug)]
struct QueuedFrame {
    payload: Vec<u8>,
    enqueued_micros: u64,
    completion: Option<Sender<()>>,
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
        let (outgoing, diagnostics) = io_driver::spawn(stream, tls_connection, incoming_tx)?;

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
        connected
            .shutdown_stream
            .shutdown(Shutdown::Both)
            .map_err(TransportError::Io)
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

pub fn read_frame_into<'buffer, R: Read>(
    reader: &mut R,
    buffer: &'buffer mut [u8],
) -> Result<&'buffer [u8], TransportError> {
    let mut header = [0u8; FRAME_HEADER_BYTES];
    reader
        .read_exact(&mut header)
        .map_err(map_io_error_for_read)?;

    let payload_size = usize::from(u16::from_be_bytes(header)) + 1;
    validate_payload_size(payload_size)?;

    if buffer.len() < payload_size {
        return Err(TransportError::BufferTooSmall {
            provided: buffer.len(),
            required: payload_size,
        });
    }

    let payload = &mut buffer[..payload_size];
    reader.read_exact(payload).map_err(map_io_error_for_read)?;
    Ok(payload)
}

pub fn write_frame<W: Write>(writer: &mut W, payload: &[u8]) -> Result<(), TransportError> {
    let frame = encode_frame(payload)?;
    writer.write_all(&frame).map_err(map_io_error_for_write)?;
    writer.flush().map_err(map_io_error_for_write)
}

fn encode_frame(payload: &[u8]) -> Result<Vec<u8>, TransportError> {
    validate_payload_size(payload.len())?;
    let header = u16::try_from(payload.len() - 1)
        .expect("payload length already validated")
        .to_be_bytes();
    let mut frame = Vec::with_capacity(FRAME_HEADER_BYTES + payload.len());
    frame.extend_from_slice(&header);
    frame.extend_from_slice(payload);
    Ok(frame)
}

#[derive(Default)]
struct FrameDecoder {
    buffered: Vec<u8>,
}

impl FrameDecoder {
    fn push(&mut self, bytes: &[u8]) -> Result<Vec<Vec<u8>>, TransportError> {
        self.buffered.extend_from_slice(bytes);
        let mut frames = Vec::new();
        loop {
            if self.buffered.len() < FRAME_HEADER_BYTES {
                break;
            }
            let payload_size =
                usize::from(u16::from_be_bytes([self.buffered[0], self.buffered[1]])) + 1;
            validate_payload_size(payload_size)?;
            let frame_size = FRAME_HEADER_BYTES + payload_size;
            if self.buffered.len() < frame_size {
                break;
            }
            frames.push(self.buffered[FRAME_HEADER_BYTES..frame_size].to_vec());
            self.buffered.drain(..frame_size);
        }
        Ok(frames)
    }
}

impl WriterQueues {
    fn new(wake: Arc<Waker>) -> Self {
        Self {
            state: Mutex::new(WriterQueueState::default()),
            ready: Condvar::new(),
            wake: QueueWake::Driver(wake),
        }
    }

    #[cfg(test)]
    fn new_for_test() -> Self {
        Self {
            state: Mutex::new(WriterQueueState::default()),
            ready: Condvar::new(),
            wake: QueueWake::Test,
        }
    }

    fn enqueue(&self, priority: QueuePriority, payload: Vec<u8>) -> Result<(), TransportError> {
        self.enqueue_until(priority, payload, None, None)
    }

    fn enqueue_with_timeout(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
        timeout: Duration,
    ) -> Result<(), TransportError> {
        self.enqueue_until(priority, payload, Some(Instant::now() + timeout), None)
    }

    fn enqueue_until(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
        deadline: Option<Instant>,
        completion: Option<Sender<()>>,
    ) -> Result<(), TransportError> {
        let mut state = self.state.lock().expect("writer queue poisoned");
        loop {
            if state.closed {
                return Err(TransportError::ConnectionClosed);
            }

            let queue_len = match priority {
                QueuePriority::Heartbeat => state.heartbeat.len(),
                QueuePriority::Urgent => state.urgent.len(),
                QueuePriority::Normal => state.normal.len(),
            };
            let capacity = match priority {
                QueuePriority::Heartbeat => HEARTBEAT_QUEUE_CAPACITY,
                QueuePriority::Urgent => URGENT_QUEUE_CAPACITY,
                QueuePriority::Normal => OUTBOUND_QUEUE_CAPACITY,
            };
            if queue_len < capacity {
                let frame = QueuedFrame {
                    payload,
                    enqueued_micros: monotonic_micros(),
                    completion,
                };
                match priority {
                    QueuePriority::Heartbeat => state.heartbeat.push_back(frame),
                    QueuePriority::Urgent => state.urgent.push_back(frame),
                    QueuePriority::Normal => state.normal.push_back(frame),
                }
                self.ready.notify_all();
                drop(state);
                self.wake_driver();
                return Ok(());
            }

            state = match deadline {
                None => self.ready.wait(state).expect("writer queue poisoned"),
                Some(deadline) => {
                    let remaining = deadline.saturating_duration_since(Instant::now());
                    if remaining.is_zero() {
                        return Err(TransportError::QueueTimeout);
                    }
                    let (state, wait_result) = self
                        .ready
                        .wait_timeout(state, remaining)
                        .expect("writer queue poisoned");
                    if wait_result.timed_out() {
                        return Err(TransportError::QueueTimeout);
                    }
                    state
                }
            };
        }
    }

    #[cfg(test)]
    fn recv_next(&self) -> Option<Vec<u8>> {
        let mut state = self.state.lock().expect("writer queue poisoned");
        loop {
            if let Some(payload) = state.heartbeat.pop_front() {
                self.ready.notify_all();
                return Some(payload.payload);
            }
            if let Some(payload) = state.urgent.pop_front() {
                self.ready.notify_all();
                return Some(payload.payload);
            }
            if let Some(payload) = state.normal.pop_front() {
                self.ready.notify_all();
                return Some(payload.payload);
            }
            if state.closed {
                return None;
            }
            state = self.ready.wait(state).expect("writer queue poisoned");
        }
    }

    fn try_recv_next(&self) -> Option<DequeuedFrame> {
        let mut state = self.state.lock().expect("writer queue poisoned");
        let frame = state
            .heartbeat
            .pop_front()
            .map(|frame| (frame, QueuePriority::Heartbeat))
            .or_else(|| {
                state
                    .urgent
                    .pop_front()
                    .map(|frame| (frame, QueuePriority::Urgent))
            })
            .or_else(|| {
                state
                    .normal
                    .pop_front()
                    .map(|frame| (frame, QueuePriority::Normal))
            });
        if frame.is_some() {
            self.ready.notify_all();
        }
        frame.map(|(frame, priority)| DequeuedFrame {
            payload: frame.payload,
            enqueued_micros: frame.enqueued_micros,
            priority,
            completion: frame.completion,
        })
    }

    fn is_closed(&self) -> bool {
        self.state.lock().expect("writer queue poisoned").closed
    }

    fn close(&self) {
        let mut state = self.state.lock().expect("writer queue poisoned");
        if state.closed {
            return;
        }
        state.closed = true;
        state.heartbeat.clear();
        state.urgent.clear();
        state.normal.clear();
        self.ready.notify_all();
        drop(state);
        self.wake_driver();
    }

    fn wake_driver(&self) {
        match &self.wake {
            QueueWake::Driver(wake) => {
                let _ = wake.wake();
            }
            #[cfg(test)]
            QueueWake::Test => {}
        }
    }

    fn try_diagnostic_snapshot(&self, snapshot: &mut TransportDiagnosticSnapshot) {
        let state = match self.state.try_lock() {
            Ok(state) => state,
            Err(TryLockError::WouldBlock) => return,
            Err(TryLockError::Poisoned(error)) => error.into_inner(),
        };
        snapshot.queue_available = true;
        snapshot.queue_closed = state.closed;
        snapshot.heartbeat_queue_depth = saturating_u32(state.heartbeat.len());
        snapshot.urgent_queue_depth = saturating_u32(state.urgent.len());
        snapshot.normal_queue_depth = saturating_u32(state.normal.len());
        snapshot.oldest_heartbeat_age_micros =
            queue_age(&state.heartbeat, snapshot.captured_micros);
        snapshot.oldest_urgent_age_micros = queue_age(&state.urgent, snapshot.captured_micros);
        snapshot.oldest_normal_age_micros = queue_age(&state.normal, snapshot.captured_micros);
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

impl QueuePriority {
    fn diagnostic_value(self) -> u8 {
        match self {
            Self::Heartbeat => 1,
            Self::Urgent => 2,
            Self::Normal => 3,
        }
    }
}

fn queue_age(queue: &VecDeque<QueuedFrame>, now: u64) -> u64 {
    queue
        .front()
        .map(|frame| elapsed_micros(now, frame.enqueued_micros))
        .unwrap_or(0)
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
        | ClientOperationCode::ConnHeartbeat => flags == 0 || flags == FLAG_RESPONSE,
        ClientOperationCode::SessionCloseNotice => flags == FLAG_NOTICE,
        ClientOperationCode::SessionDataChangedNotice
        | ClientOperationCode::ReadAt
        | ClientOperationCode::WriteAt => false,
    }
}

fn validate_payload_size(size: usize) -> Result<(), TransportError> {
    if !(MIN_FRAME_PAYLOAD_BYTES..=MAX_FRAME_PAYLOAD_BYTES).contains(&size) {
        return Err(TransportError::PayloadOutOfRange { size });
    }
    Ok(())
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

#[cfg(test)]
mod tests {
    use super::MAX_FRAME_PAYLOAD_BYTES;
    use super::OUTBOUND_QUEUE_CAPACITY;
    use super::QueuePriority;
    use super::TransportClient;
    use super::TransportDiagnosticSnapshot;
    use super::TransportEndpoint;
    use super::TransportError;
    use super::URGENT_QUEUE_CAPACITY;
    use super::WriterQueues;
    use super::configure_stream_for_transport;
    use super::monotonic_micros;
    use super::read_frame_into;
    use super::validate_urgent_control_payload;
    use super::write_frame;
    use crate::network::ClientOperationCode;
    use crate::network::FLAG_NOTICE;
    use crate::network::FLAG_RESPONSE;
    use crate::network::HEADER_SIZE;
    use crate::network::PROTOCOL_VERSION;
    use crate::network::ProtocolHeader;
    use crate::network::ProtocolStatusCode;
    use rustls::ClientConfig;
    use rustls::ClientConnection;
    use rustls::RootCertStore;
    use rustls::ServerConfig;
    use rustls::ServerConnection;
    use rustls::StreamOwned;
    use rustls::pki_types::CertificateDer;
    use rustls::pki_types::PrivateKeyDer;
    use rustls::pki_types::PrivatePkcs8KeyDer;
    use rustls::pki_types::ServerName;
    use std::io::Cursor;
    use std::io::Read;
    use std::net::{TcpListener, TcpStream};
    use std::sync::Arc;
    use std::sync::mpsc;
    use std::thread;
    use std::time::Duration;
    use std::time::Instant;

    const TEST_CERT_DER_HEX: &str = concat!(
        "3082012e3081d5a003020102020101300a06082a8648ce3d040302301431123010",
        "06035504030c096c6f63616c686f7374301e170d3230303130313030303030305a",
        "170d3430303130313030303030305a30143112301006035504030c096c6f63616c",
        "686f73743059301306072a8648ce3d020106082a8648ce3d030107034200047dac",
        "766c350a3c50e96c374686fbfd4094ebe05c27ecd513a9b4aa23b9e7758a62ad",
        "51382c120b58537d856a5377218d8d11ea4882bfacc24cc548e03ba9a7b6a318",
        "301630140603551d11040d300b82096c6f63616c686f7374300a06082a8648ce3d",
        "04030203480030450220254c6d91d2cb882810c2e2ade2330070247202f77d8bdd",
        "a28ae13b4785546616022100f95bbc40929814df9b1c61d86b67b29ad3b2f0aa",
        "687c31250d600b3e3de3df0f",
    );
    const TEST_KEY_DER_HEX: &str = concat!(
        "308187020100301306072a8648ce3d020106082a8648ce3d030107046d306b0201",
        "010420e6ae9fad547c26411d28eb6c82cadef02fd3d17de7879d89d97a54487503",
        "4e73a144034200047dac766c350a3c50e96c374686fbfd4094ebe05c27ecd513a9",
        "b4aa23b9e7758a62ad51382c120b58537d856a5377218d8d11ea4882bfacc24cc",
        "548e03ba9a7b6",
    );

    fn build_payload(op_code: ClientOperationCode, flags: u8) -> Vec<u8> {
        ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code,
            flags,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: if flags == FLAG_NOTICE { 0 } else { 1 },
            session_id: if op_code == ClientOperationCode::SessionCloseNotice {
                77
            } else {
                0
            },
        }
        .encode(&[])
    }

    fn decode_hex(value: &str) -> Vec<u8> {
        value
            .as_bytes()
            .chunks_exact(2)
            .map(|pair| {
                let pair = std::str::from_utf8(pair).expect("test DER hex should be UTF-8");
                u8::from_str_radix(pair, 16).expect("test DER hex should be valid")
            })
            .collect()
    }

    fn test_tls_configs() -> (ClientConfig, ServerConfig) {
        let certificate = CertificateDer::from(decode_hex(TEST_CERT_DER_HEX));
        let private_key =
            PrivateKeyDer::Pkcs8(PrivatePkcs8KeyDer::from(decode_hex(TEST_KEY_DER_HEX)));
        let server = ServerConfig::builder_with_protocol_versions(&[
            &rustls::version::TLS13,
            &rustls::version::TLS12,
        ])
        .with_no_client_auth()
        .with_single_cert(vec![certificate.clone()], private_key)
        .expect("test TLS server config");
        let mut roots = RootCertStore::empty();
        roots.add(certificate).expect("add test TLS root");
        let client = ClientConfig::builder_with_protocol_versions(&[
            &rustls::version::TLS13,
            &rustls::version::TLS12,
        ])
        .with_root_certificates(roots)
        .with_no_client_auth();
        (client, server)
    }

    #[test]
    fn write_frame_encodes_payload_size_minus_one() {
        let mut bytes = Vec::new();
        write_frame(&mut bytes, b"abc").expect("write_frame should succeed");
        assert_eq!(bytes, vec![0x00, 0x02, b'a', b'b', b'c']);
    }

    #[test]
    fn read_frame_into_decodes_payload() {
        let mut bytes = Cursor::new(vec![0x00, 0x02, b'a', b'b', b'c']);
        let mut buffer = [0u8; 16];
        let payload =
            read_frame_into(&mut bytes, &mut buffer).expect("read_frame_into should succeed");
        assert_eq!(payload, b"abc");
    }

    #[test]
    fn read_frame_into_rejects_small_buffer() {
        let mut bytes = Cursor::new(vec![0x00, 0x02, b'a', b'b', b'c']);
        let mut buffer = [0u8; 2];
        let error =
            read_frame_into(&mut bytes, &mut buffer).expect_err("read_frame_into should fail");
        match error {
            TransportError::BufferTooSmall { provided, required } => {
                assert_eq!(provided, 2);
                assert_eq!(required, 3);
            }
            other => panic!("unexpected error: {}", other),
        }
    }

    #[test]
    fn writer_queues_keep_normal_payloads_fifo() {
        let queues = WriterQueues::new_for_test();
        queues
            .enqueue(QueuePriority::Normal, b"first".to_vec())
            .expect("enqueue first");
        queues
            .enqueue(QueuePriority::Normal, b"second".to_vec())
            .expect("enqueue second");

        assert_eq!(queues.recv_next().expect("first payload"), b"first");
        assert_eq!(queues.recv_next().expect("second payload"), b"second");
    }

    #[test]
    fn writer_queue_diagnostic_snapshot_reports_each_lane_and_contention() {
        let queues = WriterQueues::new_for_test();
        queues
            .enqueue(
                QueuePriority::Heartbeat,
                build_payload(ClientOperationCode::ConnHeartbeat, 0),
            )
            .expect("enqueue heartbeat");
        queues
            .enqueue(
                QueuePriority::Urgent,
                build_payload(ClientOperationCode::SessionOpen, 0),
            )
            .expect("enqueue urgent");
        queues
            .enqueue(QueuePriority::Normal, b"normal".to_vec())
            .expect("enqueue normal");

        let mut snapshot = TransportDiagnosticSnapshot {
            captured_micros: monotonic_micros(),
            ..TransportDiagnosticSnapshot::default()
        };
        queues.try_diagnostic_snapshot(&mut snapshot);
        assert!(snapshot.queue_available);
        assert_eq!(snapshot.heartbeat_queue_depth, 1);
        assert_eq!(snapshot.urgent_queue_depth, 1);
        assert_eq!(snapshot.normal_queue_depth, 1);

        let state_guard = queues
            .state
            .lock()
            .expect("writer queue should not be poisoned");
        let mut contended = TransportDiagnosticSnapshot::default();
        queues.try_diagnostic_snapshot(&mut contended);
        assert!(!contended.queue_available);
        drop(state_guard);
    }

    #[test]
    fn writer_queues_prioritize_urgent_after_current_frame() {
        let queues = WriterQueues::new_for_test();
        queues
            .enqueue(QueuePriority::Normal, b"normal-one".to_vec())
            .expect("enqueue first normal");

        assert_eq!(queues.recv_next().expect("current frame"), b"normal-one");

        queues
            .enqueue(QueuePriority::Normal, b"normal-two".to_vec())
            .expect("enqueue second normal");
        queues
            .enqueue(
                QueuePriority::Urgent,
                build_payload(ClientOperationCode::ConnHeartbeat, 0),
            )
            .expect("enqueue urgent control");

        let urgent = queues.recv_next().expect("urgent payload");
        let urgent_header =
            crate::network::parse_request_header(&urgent).expect("parse urgent control");
        assert_eq!(urgent_header.op_code, ClientOperationCode::ConnHeartbeat);
        assert_eq!(queues.recv_next().expect("remaining normal"), b"normal-two");
    }

    #[test]
    fn writer_queues_bound_urgent_enqueue_when_full() {
        let queues = WriterQueues::new_for_test();
        let urgent_payload = build_payload(ClientOperationCode::ConnHeartbeat, 0);
        for _ in 0..URGENT_QUEUE_CAPACITY {
            queues
                .enqueue(QueuePriority::Urgent, urgent_payload.clone())
                .expect("urgent queue should accept capacity");
        }

        let started = Instant::now();
        let error = queues
            .enqueue_with_timeout(
                QueuePriority::Urgent,
                urgent_payload,
                Duration::from_millis(10),
            )
            .expect_err("full urgent queue should time out");

        assert!(matches!(error, TransportError::QueueTimeout));
        assert!(started.elapsed() < Duration::from_secs(1));
    }

    #[test]
    fn validate_urgent_control_payload_accepts_only_configured_control_frames() {
        let allowed = [
            build_payload(ClientOperationCode::AuthStart, 0),
            build_payload(ClientOperationCode::AuthStart, FLAG_RESPONSE),
            build_payload(ClientOperationCode::AuthFinish, 0),
            build_payload(ClientOperationCode::AuthFinish, FLAG_RESPONSE),
            build_payload(ClientOperationCode::SessionOpen, 0),
            build_payload(ClientOperationCode::SessionOpen, FLAG_RESPONSE),
            build_payload(ClientOperationCode::SessionDescribe, 0),
            build_payload(ClientOperationCode::SessionDescribe, FLAG_RESPONSE),
            build_payload(ClientOperationCode::ConnHeartbeat, 0),
            build_payload(ClientOperationCode::ConnHeartbeat, FLAG_RESPONSE),
            build_payload(ClientOperationCode::SessionCloseNotice, FLAG_NOTICE),
        ];
        for payload in allowed {
            validate_urgent_control_payload(&payload).expect("control payload should pass gate");
        }

        let disallowed = [
            build_payload(ClientOperationCode::ReadAt, 0),
            build_payload(ClientOperationCode::WriteAt, 0),
            build_payload(ClientOperationCode::SessionDataChangedNotice, FLAG_NOTICE),
            build_payload(ClientOperationCode::SessionCloseNotice, FLAG_RESPONSE),
        ];
        for payload in disallowed {
            match validate_urgent_control_payload(&payload) {
                Err(TransportError::InvalidUrgentPayload { .. }) => {}
                other => panic!("unexpected urgent gate result: {:?}", other),
            }
        }
    }

    #[test]
    fn transport_client_runs_framed_send_and_receive_loops() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener.local_addr().expect("local_addr should succeed");

        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            write_frame(&mut stream, b"server-ready").expect("server write should succeed");

            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
            let first = read_frame_into(&mut stream, &mut buffer)
                .expect("server read first frame should succeed")
                .to_vec();
            assert_eq!(first, b"client-one");
            write_frame(&mut stream, b"ack-one").expect("server ack-one should succeed");

            let second = read_frame_into(&mut stream, &mut buffer)
                .expect("server read second frame should succeed")
                .to_vec();
            assert_eq!(second, b"client-two");
            write_frame(&mut stream, b"ack-two").expect("server ack-two should succeed");
        });

        let transport = TransportClient::new(TransportEndpoint::new(address.to_string()));
        transport.connect().expect("connect should succeed");

        let ready = transport
            .recv_payload()
            .expect("client should receive ready");
        assert_eq!(ready, b"server-ready");

        transport
            .send_payload(b"client-one".to_vec())
            .expect("client first send should succeed");
        let ack_one = transport
            .recv_payload()
            .expect("client should receive ack-one");
        assert_eq!(ack_one, b"ack-one");

        transport
            .send_payload(b"client-two".to_vec())
            .expect("client second send should succeed");
        let ack_two = transport
            .recv_payload()
            .expect("client should receive ack-two");
        assert_eq!(ack_two, b"ack-two");

        transport.close().expect("close should succeed");
        server.join().expect("server thread should join");
    }

    #[test]
    fn transport_client_serializes_concurrent_recv_payload_consumers() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener.local_addr().expect("local address");
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            write_frame(&mut stream, b"first-inbound").expect("write first inbound");
            write_frame(&mut stream, b"second-inbound").expect("write second inbound");
            let mut closed = [0u8; 1];
            let _ = stream.read(&mut closed);
        });

        let transport = Arc::new(TransportClient::new(TransportEndpoint::new(
            address.to_string(),
        )));
        transport.connect().expect("connect should succeed");

        let first_transport = Arc::clone(&transport);
        let first = thread::spawn(move || first_transport.recv_payload());
        let second_transport = Arc::clone(&transport);
        let second = thread::spawn(move || second_transport.recv_payload());

        let first_payload = first
            .join()
            .expect("first receiver should join")
            .expect("first receiver should get payload");
        let second_payload = second
            .join()
            .expect("second receiver should join")
            .expect("second receiver should get payload");

        let mut received = vec![first_payload, second_payload];
        received.sort();
        assert_eq!(
            received,
            vec![b"first-inbound".to_vec(), b"second-inbound".to_vec()]
        );

        transport.close().expect("close transport");
        server.join().expect("server should join");
    }

    #[test]
    fn transport_client_wakes_idle_readiness_driver_for_outbound_frame() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener.local_addr().expect("local address");
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
            let payload = read_frame_into(&mut stream, &mut buffer)
                .expect("server should receive late outbound frame")
                .to_vec();
            assert_eq!(payload, b"late-outbound");
            write_frame(&mut stream, b"late-ack").expect("server should write ack");
        });

        let transport = TransportClient::new(TransportEndpoint::new(address.to_string()));
        transport.connect().expect("connect should succeed");
        thread::sleep(Duration::from_millis(50));
        let started = Instant::now();
        transport
            .send_payload(b"late-outbound".to_vec())
            .expect("late frame should enqueue");
        let response = transport.recv_payload().expect("late ack should arrive");
        assert_eq!(response, b"late-ack");
        assert!(started.elapsed() < Duration::from_secs(1));

        transport.close().expect("close transport");
        server.join().expect("server should join");
    }

    #[test]
    fn transport_client_reads_while_normal_output_is_backpressured() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener.local_addr().expect("local address");
        let (send_inbound_tx, send_inbound_rx) = mpsc::channel();
        let (stop_server_tx, stop_server_rx) = mpsc::channel();
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            send_inbound_rx
                .recv_timeout(Duration::from_secs(3))
                .expect("client output should become backpressured");
            write_frame(&mut stream, b"inbound-under-backpressure")
                .expect("server should write inbound frame");
            let _ = stop_server_rx.recv_timeout(Duration::from_secs(3));
        });

        let transport = Arc::new(TransportClient::new(TransportEndpoint::new(
            address.to_string(),
        )));
        transport.connect().expect("connect should succeed");

        let producer_transport = Arc::clone(&transport);
        let producer = thread::spawn(move || {
            let payload = vec![0x5a; MAX_FRAME_PAYLOAD_BYTES];
            loop {
                if producer_transport.send_payload(payload.clone()).is_err() {
                    return;
                }
            }
        });

        let queue_deadline = Instant::now() + Duration::from_secs(3);
        loop {
            let connected = transport
                .connected_state()
                .expect("transport should stay connected");
            let normal_len = connected
                .outgoing
                .state
                .lock()
                .expect("writer queue poisoned")
                .normal
                .len();
            if normal_len == OUTBOUND_QUEUE_CAPACITY {
                break;
            }
            if Instant::now() >= queue_deadline {
                transport.close().expect("close transport after timeout");
                let _ = stop_server_tx.send(());
                producer.join().expect("producer should join");
                server.join().expect("server should join");
                panic!("normal output queue did not become backpressured");
            }
            thread::yield_now();
        }

        let (receive_done_tx, receive_done_rx) = mpsc::channel();
        let receiver_transport = Arc::clone(&transport);
        let receiver = thread::spawn(move || {
            let _ = receive_done_tx.send(receiver_transport.recv_payload());
        });
        send_inbound_tx
            .send(())
            .expect("trigger server inbound frame");
        let result = receive_done_rx.recv_timeout(Duration::from_secs(1));

        transport.close().expect("close transport");
        let _ = stop_server_tx.send(());
        producer.join().expect("producer should join");
        receiver.join().expect("receiver should join");
        server.join().expect("server should join");

        match result {
            Ok(Ok(payload)) => assert_eq!(payload, b"inbound-under-backpressure"),
            Ok(Err(error)) => panic!("transport failed before receiving inbound frame: {error}"),
            Err(_) => panic!("inbound frame was starved behind backpressured normal output"),
        }
    }

    #[test]
    fn transport_client_runs_idle_readiness_driver_over_tls() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener.local_addr().expect("local address");
        let (client_config, server_config) = test_tls_configs();
        let server = thread::spawn(move || {
            let (stream, _) = listener.accept().expect("accept should succeed");
            stream
                .set_read_timeout(Some(Duration::from_secs(2)))
                .expect("set server read timeout");
            stream
                .set_write_timeout(Some(Duration::from_secs(2)))
                .expect("set server write timeout");
            let tls_connection =
                ServerConnection::new(Arc::new(server_config)).expect("server TLS connection");
            let mut tls_stream = StreamOwned::new(tls_connection, stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
            let payload = read_frame_into(&mut tls_stream, &mut buffer)
                .expect("server should receive late TLS frame")
                .to_vec();
            assert_eq!(payload, b"late-tls-one");
            let payload = read_frame_into(&mut tls_stream, &mut buffer)
                .expect("server should receive second TLS frame")
                .to_vec();
            assert_eq!(payload, b"late-tls-two");
            write_frame(&mut tls_stream, b"late-tls-ack").expect("server should write TLS ack");
        });

        let mut stream = TcpStream::connect(address).expect("connect should succeed");
        stream
            .set_read_timeout(Some(Duration::from_secs(2)))
            .expect("set client handshake read timeout");
        stream
            .set_write_timeout(Some(Duration::from_secs(2)))
            .expect("set client handshake write timeout");
        let server_name = ServerName::try_from("localhost").expect("test server name");
        let mut tls_connection = ClientConnection::new(Arc::new(client_config), server_name)
            .expect("client TLS connection");
        while tls_connection.is_handshaking() {
            tls_connection
                .complete_io(&mut stream)
                .expect("client TLS handshake should complete");
        }

        let transport = TransportClient::new(TransportEndpoint::new(address.to_string()));
        transport
            .connect_with_tls_stream(tls_connection, stream)
            .expect("attach TLS stream");
        thread::sleep(Duration::from_millis(50));
        let started = Instant::now();
        transport
            .send_payload(b"late-tls-one".to_vec())
            .expect("first late TLS frame should enqueue");
        transport
            .send_payload(b"late-tls-two".to_vec())
            .expect("second late TLS frame should enqueue");
        let response = transport
            .recv_payload()
            .expect("late TLS ack should arrive");
        assert_eq!(response, b"late-tls-ack");
        assert!(started.elapsed() < Duration::from_secs(1));

        transport.close().expect("close TLS transport");
        server.join().expect("TLS server should join");
    }

    #[test]
    fn transport_configuration_uses_nonblocking_socket_without_io_timeouts() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener.local_addr().expect("local address");
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            let mut closed = [0u8; 1];
            let _ = stream.read(&mut closed);
        });
        let mut stream = TcpStream::connect(address).expect("connect should succeed");
        stream
            .set_read_timeout(Some(Duration::from_millis(25)))
            .expect("set initial read timeout");
        stream
            .set_write_timeout(Some(Duration::from_millis(25)))
            .expect("set initial write timeout");

        configure_stream_for_transport(&stream).expect("configure transport stream");

        assert_eq!(stream.read_timeout().expect("read timeout"), None);
        assert_eq!(stream.write_timeout().expect("write timeout"), None);
        let started = Instant::now();
        let error = stream
            .read(&mut [0u8; 1])
            .expect_err("idle nonblocking read should not wait");
        assert_eq!(error.kind(), std::io::ErrorKind::WouldBlock);
        assert!(started.elapsed() < Duration::from_secs(1));

        drop(stream);
        server.join().expect("server should join");
    }

    #[test]
    fn transport_client_can_attach_a_preconnected_stream() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener.local_addr().expect("local addr should succeed");

        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            write_frame(&mut stream, b"attached").expect("server write should succeed");
        });

        let transport = TransportClient::new(TransportEndpoint::new(address.to_string()));
        let stream = transport.open_stream().expect("open_stream should succeed");
        transport
            .connect_with_stream(stream)
            .expect("connect_with_stream should succeed");

        let payload = transport
            .recv_payload()
            .expect("recv payload should succeed");
        assert_eq!(payload, b"attached");

        transport.close().expect("close should succeed");
        server.join().expect("server should join");
    }
}
