use std::collections::VecDeque;
use std::error::Error;
use std::fmt;
use std::io;
use std::io::Read;
use std::io::Write;
use std::net::Shutdown;
use std::net::TcpStream;
use std::net::ToSocketAddrs;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::mpsc;
use std::sync::mpsc::Receiver;
use std::thread;
use std::time::Duration;
use std::time::Instant;
use std::time::SystemTime;

use super::diagnostic::DiagnosticController;
use super::diagnostic::DiagnosticRecorder;
use super::protocol_client::ClientOperationCode;
use super::protocol_client::FLAG_NOTICE;
use super::protocol_client::FLAG_RESPONSE;
use super::protocol_client::parse_header;
use super::trace::TraceController;
use super::trace::TraceEventKind;
use super::trace::TraceRecorder;
use super::trace::TraceSnapshot;

pub const FRAME_HEADER_BYTES: usize = 2;
pub const MIN_FRAME_PAYLOAD_BYTES: usize = 1;
// The actual payload bytes carried by one framed transport packet.
pub const MAX_FRAME_PAYLOAD_BYTES: usize = 65_536;
const OUTBOUND_QUEUE_CAPACITY: usize = 64;
const URGENT_QUEUE_CAPACITY: usize = 16;
const HEARTBEAT_QUEUE_CAPACITY: usize = 4;
const TCP_CONNECT_TIMEOUT: Duration = Duration::from_secs(5);
const URGENT_ENQUEUE_TIMEOUT: Duration = Duration::from_secs(5);
const IO_POLL_TIMEOUT: Duration = Duration::from_millis(10);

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
    trace: TraceController,
    diagnostic: DiagnosticController,
    last_error_snapshot: Mutex<Option<TransportDebugSnapshot>>,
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
    debug: Arc<TransportDebugState>,
    trace: TraceRecorder,
    incoming_rx: Mutex<Receiver<InboundEvent>>,
}

type InboundEvent = Result<Vec<u8>, TransportError>;

#[derive(Debug)]
struct WriterQueues {
    state: Mutex<WriterQueueState>,
    ready: Condvar,
    trace: Option<TraceRecorder>,
}

#[derive(Debug, Default)]
struct WriterQueueState {
    heartbeat: VecDeque<OutboundFrame>,
    urgent: VecDeque<OutboundFrame>,
    normal: VecDeque<OutboundFrame>,
    closed: bool,
}

#[derive(Debug)]
struct OutboundFrame {
    payload: Vec<u8>,
    priority: QueuePriority,
    frame_id: u64,
    enqueued_at: Instant,
}

#[derive(Debug)]
struct TransportDebugState {
    state: Mutex<TransportDebugStateInner>,
}

#[derive(Debug)]
struct TransportDebugStateInner {
    phase: &'static str,
    phase_since: Instant,
    decoder_buffered: usize,
    inbound_pending: usize,
    current: Option<CurrentOutboundFrame>,
    urgent_writes_started: u64,
    urgent_writes_completed: u64,
}

#[derive(Debug)]
struct CurrentOutboundFrame {
    priority: QueuePriority,
    payload_len: usize,
    written: usize,
    started_at: Instant,
}

#[derive(Debug, Clone)]
pub struct TransportDebugSnapshot {
    pub captured_at: SystemTime,
    pub phase: String,
    pub phase_age: Duration,
    pub decoder_buffered: usize,
    pub inbound_pending: usize,
    pub heartbeat_queue_len: usize,
    pub urgent_queue_len: usize,
    pub normal_queue_len: usize,
    pub heartbeat_oldest_age: Duration,
    pub urgent_oldest_age: Duration,
    pub normal_oldest_age: Duration,
    pub current_priority: Option<String>,
    pub current_payload_len: usize,
    pub current_written: usize,
    pub current_frame_age: Duration,
    pub urgent_writes_started: u64,
    pub urgent_writes_completed: u64,
    pub trace: TraceSnapshot,
}

impl TransportDebugSnapshot {
    fn disconnected(trace: TraceSnapshot) -> Self {
        Self {
            captured_at: SystemTime::now(),
            phase: "disconnected".to_string(),
            phase_age: Duration::ZERO,
            decoder_buffered: 0,
            inbound_pending: 0,
            heartbeat_queue_len: 0,
            urgent_queue_len: 0,
            normal_queue_len: 0,
            heartbeat_oldest_age: Duration::ZERO,
            urgent_oldest_age: Duration::ZERO,
            normal_oldest_age: Duration::ZERO,
            current_priority: None,
            current_payload_len: 0,
            current_written: 0,
            current_frame_age: Duration::ZERO,
            urgent_writes_started: 0,
            urgent_writes_completed: 0,
            trace,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum QueuePriority {
    Urgent,
    Normal,
    Heartbeat,
}

impl TransportDebugState {
    fn new() -> Self {
        Self {
            state: Mutex::new(TransportDebugStateInner {
                phase: "created",
                phase_since: Instant::now(),
                decoder_buffered: 0,
                inbound_pending: 0,
                current: None,
                urgent_writes_started: 0,
                urgent_writes_completed: 0,
            }),
        }
    }

    fn set_phase(&self, phase: &'static str) {
        let mut state = self.state.lock().expect("transport debug state poisoned");
        if state.phase != phase {
            state.phase = phase;
            state.phase_since = Instant::now();
        }
    }

    fn set_decoder_buffered(&self, buffered: usize) {
        self.state
            .lock()
            .expect("transport debug state poisoned")
            .decoder_buffered = buffered;
    }

    fn inbound_received(&self) {
        self.state
            .lock()
            .expect("transport debug state poisoned")
            .inbound_pending += 1;
    }

    fn inbound_consumed(&self) {
        let mut state = self.state.lock().expect("transport debug state poisoned");
        state.inbound_pending = state.inbound_pending.saturating_sub(1);
    }

    fn begin_write(&self, frame: &OutboundFrame, priority: QueuePriority) {
        let mut state = self.state.lock().expect("transport debug state poisoned");
        state.phase = "write_frame";
        state.phase_since = Instant::now();
        state.current = Some(CurrentOutboundFrame {
            priority,
            payload_len: frame.payload.len(),
            written: 0,
            started_at: Instant::now(),
        });
        if priority != QueuePriority::Normal {
            state.urgent_writes_started += 1;
        }
    }

    fn write_progress(&self, written: usize) {
        let mut state = self.state.lock().expect("transport debug state poisoned");
        if let Some(current) = state.current.as_mut() {
            current.written += written;
        }
    }

    fn end_write(&self, success: bool) {
        let mut state = self.state.lock().expect("transport debug state poisoned");
        if success
            && state
                .current
                .as_ref()
                .is_some_and(|current| current.priority != QueuePriority::Normal)
        {
            state.urgent_writes_completed += 1;
        }
        state.current = None;
    }

    fn snapshot(&self, now: Instant) -> TransportDebugStateInnerSnapshot {
        let state = self.state.lock().expect("transport debug state poisoned");
        TransportDebugStateInnerSnapshot {
            phase: state.phase.to_string(),
            phase_age: now.saturating_duration_since(state.phase_since),
            decoder_buffered: state.decoder_buffered,
            inbound_pending: state.inbound_pending,
            current_priority: state.current.as_ref().map(|current| current.priority),
            current_payload_len: state
                .current
                .as_ref()
                .map_or(0, |current| current.payload_len),
            current_written: state.current.as_ref().map_or(0, |current| current.written),
            current_frame_age: state.current.as_ref().map_or(Duration::ZERO, |current| {
                now.saturating_duration_since(current.started_at)
            }),
            urgent_writes_started: state.urgent_writes_started,
            urgent_writes_completed: state.urgent_writes_completed,
        }
    }
}

#[derive(Debug)]
struct TransportDebugStateInnerSnapshot {
    phase: String,
    phase_age: Duration,
    decoder_buffered: usize,
    inbound_pending: usize,
    current_priority: Option<QueuePriority>,
    current_payload_len: usize,
    current_written: usize,
    current_frame_age: Duration,
    urgent_writes_started: u64,
    urgent_writes_completed: u64,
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
            trace: TraceController::from_env("rust-client"),
            diagnostic: DiagnosticController::from_env("rust-client"),
            last_error_snapshot: Mutex::new(None),
        }
    }

    pub(crate) fn new_with_trace_directory(
        endpoint: TransportEndpoint,
        trace_directory: Option<PathBuf>,
    ) -> Self {
        Self {
            endpoint,
            state: Arc::new(Mutex::new(TransportState::Disconnected)),
            trace: TraceController::new(trace_directory.as_deref(), "rust-client"),
            diagnostic: DiagnosticController::new(trace_directory.as_deref(), "rust-client"),
            last_error_snapshot: Mutex::new(None),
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
        self.connect_with_io(Box::new(stream), shutdown_stream)
    }

    pub(crate) fn connect_with_wrapped_stream<S>(
        &self,
        stream: S,
        shutdown_stream: TcpStream,
    ) -> Result<(), TransportError>
    where
        S: Read + Write + Send + 'static,
    {
        shutdown_stream
            .set_write_timeout(Some(TCP_CONNECT_TIMEOUT))
            .map_err(TransportError::Io)?;
        self.connect_with_io(Box::new(stream), shutdown_stream)
    }

    fn connect_with_io(
        &self,
        stream: Box<dyn TransportIo>,
        shutdown_stream: TcpStream,
    ) -> Result<(), TransportError> {
        let mut state = self.state.lock().expect("transport state poisoned");
        if matches!(&*state, TransportState::Connected(_)) {
            return Err(TransportError::AlreadyConnected);
        }
        let trace = self.trace.recorder();
        let diagnostic = self.diagnostic.recorder();
        *self
            .last_error_snapshot
            .lock()
            .expect("transport error snapshot poisoned") = None;
        let outgoing = Arc::new(WriterQueues::with_trace(Some(trace.clone())));
        let debug = Arc::new(TransportDebugState::new());
        let (incoming_tx, incoming_rx) = mpsc::channel();

        spawn_io_loop(
            stream,
            Arc::clone(&outgoing),
            Arc::clone(&debug),
            trace.clone(),
            diagnostic.clone(),
            incoming_tx,
        );

        *state = TransportState::Connected(Arc::new(ConnectedTransport {
            shutdown_stream: Arc::new(shutdown_stream),
            outgoing,
            debug,
            trace,
            incoming_rx: Mutex::new(incoming_rx),
        }));
        Ok(())
    }

    pub fn is_connected(&self) -> bool {
        matches!(
            &*self.state.lock().expect("transport state poisoned"),
            TransportState::Connected(_)
        )
    }

    pub(crate) fn debug_snapshot(&self) -> TransportDebugSnapshot {
        let Ok(state) = self.state.lock() else {
            return TransportDebugSnapshot::disconnected(self.trace.recorder().snapshot());
        };
        let TransportState::Connected(connected) = &*state else {
            if let Some(snapshot) = self
                .last_error_snapshot
                .lock()
                .expect("transport error snapshot poisoned")
                .as_ref()
                .cloned()
            {
                return snapshot;
            }
            return TransportDebugSnapshot::disconnected(self.trace.recorder().snapshot());
        };
        connected.debug_snapshot()
    }

    pub(crate) fn trace_scsi_request(
        &self,
        operation: super::trace::TraceIoOperation,
        session_id: u64,
        offset: u64,
        length: u32,
    ) -> super::trace::TraceSpan {
        let recorder = self.trace.recorder();
        let operation_id = recorder.next_id();
        recorder.record_io(
            TraceEventKind::ScsiRequest,
            operation_id,
            0,
            session_id,
            operation.opcode(),
            offset,
            length,
            Duration::ZERO,
            true,
        );
        super::trace::TraceSpan {
            recorder: Some(recorder),
            operation_id,
            opcode: operation.opcode(),
            session_id,
            offset,
            length,
            started_at: Instant::now(),
        }
    }

    pub(crate) fn trace_request_response(
        &self,
        request_id: u64,
        session_id: u64,
        opcode: ClientOperationCode,
        offset: Option<u64>,
        length: Option<u32>,
        duration: Duration,
        result: bool,
    ) {
        let kind = if matches!(
            opcode,
            ClientOperationCode::ReadAt | ClientOperationCode::WriteAt
        ) {
            TraceEventKind::DataResponse
        } else {
            TraceEventKind::ControlResponse
        };
        self.trace.recorder().record_io(
            kind,
            0,
            request_id,
            session_id,
            opcode as u8,
            offset.unwrap_or(0),
            length.unwrap_or(0),
            duration,
            result,
        );
    }

    pub(crate) fn record_drop_debug(&self) {
        let recorder = self.trace.recorder();
        recorder.record_drop_marker();
        recorder.flush_for_drop(Duration::from_millis(200));
    }

    pub(crate) fn write_drop_debug(&self, report: &str) {
        self.trace.write_drop_debug(report);
    }

    pub(crate) fn begin_diagnostic_incident(&self, trigger: &str) -> u64 {
        self.diagnostic.recorder().begin_incident(trigger)
    }

    pub(crate) fn end_diagnostic_incident(&self, incident_id: u64) {
        let recorder = self.diagnostic.recorder();
        recorder.end_incident(incident_id);
        recorder.flush_for_drop(Duration::from_millis(200));
    }

    pub(crate) fn record_diagnostic_event(
        &self,
        incident_id: u64,
        layer: &str,
        event: &str,
        fields: impl std::fmt::Display,
    ) {
        self.diagnostic
            .recorder()
            .record_event(incident_id, layer, event, fields);
    }

    pub(crate) fn record_diagnostic_transport_error(
        &self,
        incident_id: u64,
        api: &str,
        phase: &str,
        error: &TransportError,
    ) {
        let (raw_os_error, error_text) = match error {
            TransportError::Io(error) => (error.raw_os_error(), error.to_string()),
            _ => (None, error.to_string()),
        };
        self.diagnostic.recorder().record_transport_error(
            incident_id,
            api,
            phase,
            &error_text,
            raw_os_error,
        );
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

    pub fn recv_payload(&self) -> Result<Vec<u8>, TransportError> {
        let connected = self.connected_state()?;
        let receiver = connected
            .incoming_rx
            .lock()
            .expect("transport incoming receiver poisoned");

        match receiver.recv() {
            Ok(Ok(payload)) => {
                connected.debug.inbound_consumed();
                Ok(payload)
            }
            Ok(Err(error)) => {
                connected.debug.inbound_consumed();
                *self
                    .last_error_snapshot
                    .lock()
                    .expect("transport error snapshot poisoned") = Some(connected.debug_snapshot());
                self.mark_disconnected();
                Err(error)
            }
            Err(_) => {
                *self
                    .last_error_snapshot
                    .lock()
                    .expect("transport error snapshot poisoned") = Some(connected.debug_snapshot());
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
        connected.trace.flush_for_drop(Duration::from_millis(200));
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
        let mut state = self.state.lock().expect("transport state poisoned");
        *state = TransportState::Disconnected;
    }

    fn enqueue_payload(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
    ) -> Result<(), TransportError> {
        let connected = self.connected_state()?;
        let frame_id = connected.trace.next_id();
        let result = connected
            .outgoing
            .enqueue_with_frame_id(priority, payload, frame_id)
            .map_err(|error| {
                if matches!(error, TransportError::ConnectionClosed) {
                    self.mark_disconnected();
                }
                error
            });
        result
    }

    fn enqueue_payload_with_timeout(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
        timeout: Duration,
    ) -> Result<(), TransportError> {
        let connected = self.connected_state()?;
        let frame_id = connected.trace.next_id();
        let result = connected
            .outgoing
            .enqueue_with_frame_id_with_timeout(priority, payload, frame_id, timeout)
            .map_err(|error| {
                if matches!(error, TransportError::ConnectionClosed) {
                    self.mark_disconnected();
                }
                error
            });
        result
    }
}

impl ConnectedTransport {
    fn debug_snapshot(&self) -> TransportDebugSnapshot {
        let now = Instant::now();
        let queues = self.outgoing.snapshot(now);
        let debug = self.debug.snapshot(now);
        TransportDebugSnapshot {
            captured_at: SystemTime::now(),
            phase: debug.phase,
            phase_age: debug.phase_age,
            decoder_buffered: debug.decoder_buffered,
            inbound_pending: debug.inbound_pending,
            heartbeat_queue_len: queues.heartbeat_len,
            urgent_queue_len: queues.urgent_len,
            normal_queue_len: queues.normal_len,
            heartbeat_oldest_age: queues.heartbeat_oldest_age,
            urgent_oldest_age: queues.urgent_oldest_age,
            normal_oldest_age: queues.normal_oldest_age,
            current_priority: debug.current_priority.map(queue_priority_name),
            current_payload_len: debug.current_payload_len,
            current_written: debug.current_written,
            current_frame_age: debug.current_frame_age,
            urgent_writes_started: debug.urgent_writes_started,
            urgent_writes_completed: debug.urgent_writes_completed,
            trace: self.trace.snapshot(),
        }
    }
}

pub(crate) fn configure_stream_for_transport(stream: &TcpStream) -> Result<(), TransportError> {
    stream
        .set_read_timeout(Some(IO_POLL_TIMEOUT))
        .map_err(TransportError::Io)?;
    stream
        .set_write_timeout(Some(TCP_CONNECT_TIMEOUT))
        .map_err(TransportError::Io)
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
    write_frame_with_progress(writer, payload, |_| {})
}

fn write_frame_with_progress<W: Write>(
    writer: &mut W,
    payload: &[u8],
    mut progress: impl FnMut(usize),
) -> Result<(), TransportError> {
    validate_payload_size(payload.len())?;

    let header = u16::try_from(payload.len() - 1)
        .expect("payload length already validated")
        .to_be_bytes();

    write_all_with_progress(writer, &header, &mut progress).map_err(map_io_error_for_write)?;
    write_all_with_progress(writer, payload, &mut progress).map_err(map_io_error_for_write)?;
    writer.flush().map_err(map_io_error_for_write)
}

fn write_all_with_progress<W: Write>(
    writer: &mut W,
    mut bytes: &[u8],
    progress: &mut impl FnMut(usize),
) -> io::Result<()> {
    while !bytes.is_empty() {
        let written = writer.write(bytes)?;
        if written == 0 {
            return Err(io::Error::from(io::ErrorKind::WriteZero));
        }
        progress(written);
        bytes = &bytes[written..];
    }
    Ok(())
}

trait TransportIo: Read + Write + Send {}
impl<T: Read + Write + Send> TransportIo for T {}

fn spawn_io_loop(
    mut stream: Box<dyn TransportIo>,
    outgoing: Arc<WriterQueues>,
    debug: Arc<TransportDebugState>,
    trace: TraceRecorder,
    diagnostic: DiagnosticRecorder,
    incoming_tx: mpsc::Sender<InboundEvent>,
) {
    thread::spawn(move || {
        let mut decoder = FrameDecoder::default();
        let mut read_buffer = [0u8; 8192];
        loop {
            if let Some(frame) = outgoing.try_recv_next_frame() {
                debug.begin_write(&frame, outgoing.priority_of(&frame));
                let started_at = Instant::now();
                let (request_id, session_id, opcode) = trace_frame_fields(&frame.payload);
                trace.record_frame(
                    TraceEventKind::FrameSendBegin,
                    frame.frame_id,
                    request_id,
                    session_id,
                    opcode,
                    frame.priority as u8,
                    frame.payload.len(),
                    started_at.saturating_duration_since(frame.enqueued_at),
                    true,
                );
                let write_result =
                    write_frame_with_progress(&mut stream, &frame.payload, |written| {
                        debug.write_progress(written);
                    });
                debug.end_write(write_result.is_ok());
                trace.record_frame(
                    TraceEventKind::FrameSendEnd,
                    frame.frame_id,
                    request_id,
                    session_id,
                    opcode,
                    frame.priority as u8,
                    frame.payload.len(),
                    started_at.elapsed(),
                    write_result.is_ok(),
                );
                if let Err(error) = write_result {
                    diagnostic.record_transport_error(
                        0,
                        "send",
                        "write_frame",
                        &error.to_string(),
                        transport_error_raw_os_error(&error),
                    );
                    outgoing.close();
                    let _ = incoming_tx.send(Err(error));
                    return;
                }
            }

            debug.set_phase("read_socket");
            match stream.read(&mut read_buffer) {
                Ok(0) => {
                    outgoing.close();
                    let _ = incoming_tx.send(Err(TransportError::ConnectionClosed));
                    return;
                }
                Ok(read) => match decoder.push(&read_buffer[..read]) {
                    Ok(frames) => {
                        debug.set_decoder_buffered(decoder.buffered.len());
                        for frame in frames {
                            let (request_id, session_id, opcode) = trace_frame_fields(&frame);
                            trace.record_frame(
                                TraceEventKind::FrameReceived,
                                trace.next_id(),
                                request_id,
                                session_id,
                                opcode,
                                1,
                                frame.len(),
                                Duration::ZERO,
                                true,
                            );
                            debug.inbound_received();
                            if incoming_tx.send(Ok(frame)).is_err() {
                                outgoing.close();
                                return;
                            }
                        }
                    }
                    Err(error) => {
                        debug.set_decoder_buffered(decoder.buffered.len());
                        outgoing.close();
                        let _ = incoming_tx.send(Err(error));
                        return;
                    }
                },
                Err(error)
                    if matches!(
                        error.kind(),
                        io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut
                    ) => {}
                Err(error) => {
                    diagnostic.record_io_error(0, "recv", "read_socket", &error);
                    let error = map_io_error_for_read(error);
                    outgoing.close();
                    let _ = incoming_tx.send(Err(error));
                    return;
                }
            }

            if outgoing.is_closed() {
                return;
            }
        }
    });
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
    #[cfg(test)]
    fn new() -> Self {
        Self::with_trace(None)
    }

    fn with_trace(trace: Option<TraceRecorder>) -> Self {
        Self {
            state: Mutex::new(WriterQueueState::default()),
            ready: Condvar::new(),
            trace,
        }
    }

    #[cfg(test)]
    fn enqueue(&self, priority: QueuePriority, payload: Vec<u8>) -> Result<(), TransportError> {
        self.enqueue_with_frame_id(priority, payload, 0)
    }

    fn enqueue_with_frame_id(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
        frame_id: u64,
    ) -> Result<(), TransportError> {
        self.enqueue_until(priority, payload, frame_id, None)
    }

    #[cfg(test)]
    fn enqueue_with_timeout(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
        timeout: Duration,
    ) -> Result<(), TransportError> {
        self.enqueue_with_frame_id_with_timeout(priority, payload, 0, timeout)
    }

    fn enqueue_with_frame_id_with_timeout(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
        frame_id: u64,
        timeout: Duration,
    ) -> Result<(), TransportError> {
        self.enqueue_until(priority, payload, frame_id, Some(Instant::now() + timeout))
    }

    fn enqueue_until(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
        frame_id: u64,
        deadline: Option<Instant>,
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
                let payload_len = payload.len();
                let (request_id, session_id, opcode) = trace_frame_fields(&payload);
                let frame = OutboundFrame {
                    payload,
                    priority,
                    frame_id,
                    enqueued_at: Instant::now(),
                };
                match priority {
                    QueuePriority::Heartbeat => state.heartbeat.push_back(frame),
                    QueuePriority::Urgent => state.urgent.push_back(frame),
                    QueuePriority::Normal => state.normal.push_back(frame),
                }
                if let Some(trace) = self.trace.as_ref() {
                    trace.record_frame(
                        if priority == QueuePriority::Normal {
                            TraceEventKind::DataQueue
                        } else {
                            TraceEventKind::ControlQueue
                        },
                        frame_id,
                        request_id,
                        session_id,
                        opcode,
                        priority as u8,
                        payload_len,
                        Duration::ZERO,
                        true,
                    );
                }
                self.ready.notify_all();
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

    fn try_recv_next_frame(&self) -> Option<OutboundFrame> {
        let mut state = self.state.lock().expect("writer queue poisoned");
        let payload = state
            .heartbeat
            .pop_front()
            .or_else(|| state.urgent.pop_front())
            .or_else(|| state.normal.pop_front());
        if payload.is_some() {
            self.ready.notify_all();
        }
        payload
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
    }

    fn priority_of(&self, frame: &OutboundFrame) -> QueuePriority {
        frame.priority
    }

    fn snapshot(&self, now: Instant) -> WriterQueueSnapshot {
        let state = self.state.lock().expect("writer queue poisoned");
        WriterQueueSnapshot {
            heartbeat_len: state.heartbeat.len(),
            urgent_len: state.urgent.len(),
            normal_len: state.normal.len(),
            heartbeat_oldest_age: oldest_outbound_age(&state.heartbeat, now),
            urgent_oldest_age: oldest_outbound_age(&state.urgent, now),
            normal_oldest_age: oldest_outbound_age(&state.normal, now),
        }
    }
}

#[derive(Debug)]
struct WriterQueueSnapshot {
    heartbeat_len: usize,
    urgent_len: usize,
    normal_len: usize,
    heartbeat_oldest_age: Duration,
    urgent_oldest_age: Duration,
    normal_oldest_age: Duration,
}

fn oldest_outbound_age(queue: &VecDeque<OutboundFrame>, now: Instant) -> Duration {
    queue.front().map_or(Duration::ZERO, |frame| {
        now.saturating_duration_since(frame.enqueued_at)
    })
}

fn queue_priority_name(priority: QueuePriority) -> String {
    match priority {
        QueuePriority::Heartbeat => "heartbeat".to_string(),
        QueuePriority::Urgent => "urgent".to_string(),
        QueuePriority::Normal => "normal".to_string(),
    }
}

fn trace_frame_fields(payload: &[u8]) -> (u64, u64, u8) {
    parse_header(payload)
        .map(|header| (header.request_id, header.session_id, header.op_code as u8))
        .unwrap_or((0, 0, 0))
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

fn transport_error_raw_os_error(error: &TransportError) -> Option<i32> {
    match error {
        TransportError::Io(error) => error.raw_os_error(),
        _ => None,
    }
}

#[cfg(test)]
mod tests {
    use super::MAX_FRAME_PAYLOAD_BYTES;
    use super::QueuePriority;
    use super::TransportClient;
    use super::TransportDebugState;
    use super::TransportEndpoint;
    use super::TransportError;
    use super::URGENT_QUEUE_CAPACITY;
    use super::WriterQueues;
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
    use std::collections::VecDeque;
    use std::io::Cursor;
    use std::io::{self, Read, Write};
    use std::net::{TcpListener, TcpStream};
    use std::sync::{Arc, Condvar, Mutex, mpsc};
    use std::thread;
    use std::time::Duration;
    use std::time::Instant;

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

    struct ControlledIo {
        state: Arc<(Mutex<ControlledIoState>, Condvar)>,
        write_started: mpsc::Sender<()>,
    }

    struct ControlledIoController {
        state: Arc<(Mutex<ControlledIoState>, Condvar)>,
        write_started: mpsc::Receiver<()>,
    }

    struct ControlledIoState {
        read_buffer: VecDeque<u8>,
        release_write: bool,
        closed: bool,
    }

    fn controlled_io() -> (ControlledIo, ControlledIoController) {
        let state = Arc::new((
            Mutex::new(ControlledIoState {
                read_buffer: VecDeque::new(),
                release_write: false,
                closed: false,
            }),
            Condvar::new(),
        ));
        let (write_started, write_started_rx) = mpsc::channel();
        (
            ControlledIo {
                state: Arc::clone(&state),
                write_started,
            },
            ControlledIoController {
                state,
                write_started: write_started_rx,
            },
        )
    }

    impl ControlledIoController {
        fn wait_write_started(&self) {
            self.write_started
                .recv_timeout(Duration::from_secs(1))
                .expect("controlled write should start");
        }

        fn inject_payload(&self, payload: &[u8]) {
            let mut frame = Vec::new();
            write_frame(&mut frame, payload).expect("test frame should encode");

            let (lock, ready) = &*self.state;
            let mut state = lock.lock().expect("controlled io state poisoned");
            state.read_buffer.extend(frame);
            ready.notify_all();
        }

        fn release_write(&self) {
            let (lock, ready) = &*self.state;
            let mut state = lock.lock().expect("controlled io state poisoned");
            state.release_write = true;
            ready.notify_all();
        }

        fn close(&self) {
            let (lock, ready) = &*self.state;
            let mut state = lock.lock().expect("controlled io state poisoned");
            state.closed = true;
            state.release_write = true;
            ready.notify_all();
        }
    }

    impl Read for ControlledIo {
        fn read(&mut self, buffer: &mut [u8]) -> io::Result<usize> {
            let (lock, ready) = &*self.state;
            let mut state = lock.lock().expect("controlled io state poisoned");
            loop {
                if !state.read_buffer.is_empty() {
                    let count = buffer.len().min(state.read_buffer.len());
                    for slot in &mut buffer[..count] {
                        *slot = state.read_buffer.pop_front().expect("buffer has data");
                    }
                    return Ok(count);
                }
                if state.closed {
                    return Err(io::Error::new(
                        io::ErrorKind::BrokenPipe,
                        "controlled io closed",
                    ));
                }
                state = ready.wait(state).expect("controlled io state poisoned");
            }
        }
    }

    impl Write for ControlledIo {
        fn write(&mut self, buffer: &[u8]) -> io::Result<usize> {
            if buffer.len() == 2 {
                return Ok(buffer.len());
            }

            let _ = self.write_started.send(());
            let (lock, ready) = &*self.state;
            let mut state = lock.lock().expect("controlled io state poisoned");
            while !state.release_write && !state.closed {
                state = ready.wait(state).expect("controlled io state poisoned");
            }
            if state.closed {
                return Err(io::Error::new(
                    io::ErrorKind::BrokenPipe,
                    "controlled io closed",
                ));
            }
            state.release_write = false;
            Ok(buffer.len())
        }

        fn flush(&mut self) -> io::Result<()> {
            Ok(())
        }
    }

    fn shutdown_stream_pair() -> (TcpStream, TcpStream) {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind shutdown listener");
        let client = TcpStream::connect(listener.local_addr().expect("shutdown address"))
            .expect("connect shutdown stream");
        let server = listener.accept().expect("accept shutdown stream").0;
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
        let queues = WriterQueues::new();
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
    fn writer_queues_prioritize_urgent_after_current_frame() {
        let queues = WriterQueues::new();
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
    fn transport_debug_snapshot_separates_current_frame_and_urgent_queue() {
        let queues = WriterQueues::new();
        queues
            .enqueue(QueuePriority::Normal, b"normal-current".to_vec())
            .expect("enqueue normal frame");
        let current = queues.try_recv_next_frame().expect("select current frame");
        queues
            .enqueue(
                QueuePriority::Heartbeat,
                build_payload(ClientOperationCode::ConnHeartbeat, 0),
            )
            .expect("enqueue heartbeat frame");

        let debug = TransportDebugState::new();
        debug.begin_write(&current, current.priority);
        debug.write_progress(3);
        let now = Instant::now();
        let queue_snapshot = queues.snapshot(now);
        let io_snapshot = debug.snapshot(now);

        assert_eq!(queue_snapshot.heartbeat_len, 1);
        assert_eq!(io_snapshot.current_priority, Some(QueuePriority::Normal));
        assert_eq!(io_snapshot.current_payload_len, b"normal-current".len());
        assert_eq!(io_snapshot.current_written, 3);
        assert!(io_snapshot.current_frame_age >= Duration::ZERO);
    }

    #[test]
    fn writer_queues_bound_urgent_enqueue_when_full() {
        let queues = WriterQueues::new();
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
        let (io, controller) = controlled_io();
        let (shutdown_stream, _shutdown_peer) = shutdown_stream_pair();
        let transport = Arc::new(TransportClient::new(TransportEndpoint::new(
            "controlled://transport".to_string(),
        )));
        transport
            .connect_with_wrapped_stream(io, shutdown_stream)
            .expect("connect with controlled stream should succeed");

        let first_transport = Arc::clone(&transport);
        let first = thread::spawn(move || first_transport.recv_payload());
        let second_transport = Arc::clone(&transport);
        let second = thread::spawn(move || second_transport.recv_payload());

        controller.inject_payload(b"first-inbound");
        controller.inject_payload(b"second-inbound");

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

        controller.close();
        transport.close().expect("close controlled transport");
    }

    #[test]
    fn transport_client_does_not_starve_inbound_response_behind_queued_normal_frame() {
        let (io, controller) = controlled_io();
        let (shutdown_stream, _shutdown_peer) = shutdown_stream_pair();
        let transport = Arc::new(TransportClient::new(TransportEndpoint::new(
            "controlled://transport".to_string(),
        )));
        transport
            .connect_with_wrapped_stream(io, shutdown_stream)
            .expect("connect with controlled stream should succeed");

        transport
            .send_payload(vec![0xA5; 8])
            .expect("first normal frame should enqueue");
        controller.wait_write_started();

        transport
            .send_payload(vec![0x5A; 8])
            .expect("second normal frame should stay queued");

        let receive_transport = Arc::clone(&transport);
        let (receive_done_tx, receive_done_rx) = mpsc::channel();
        thread::spawn(move || {
            let _ = receive_done_tx.send(receive_transport.recv_payload());
        });
        controller.inject_payload(b"heartbeat-response");
        controller.release_write();

        let result = receive_done_rx.recv_timeout(Duration::from_millis(200));
        match result {
            Ok(Ok(payload)) => assert_eq!(payload, b"heartbeat-response"),
            Ok(Err(error)) => panic!("transport failed before receiving response: {error}"),
            Err(_) => {
                controller.close();
                let _ = transport.close();
                let _ = receive_done_rx.recv_timeout(Duration::from_secs(1));
                panic!("inbound response was starved behind queued normal output");
            }
        }

        controller.close();
        transport.close().expect("close controlled transport");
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
