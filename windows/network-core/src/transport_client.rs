use std::error::Error;
use std::fmt;
use std::io;
use std::net::Shutdown;
use std::net::TcpStream;
use std::net::ToSocketAddrs;
use std::sync::Arc;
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

use mio::Waker;
use rustls::ClientConnection;

use crate::diagnostics::TransportDiagnosticSnapshot;
use crate::diagnostics::elapsed_micros;
use crate::diagnostics::monotonic_micros;

mod bandwidth;
mod capacity;
mod frames;
mod io_driver;

#[cfg(test)]
mod tests;

pub use self::frames::read_frame_into;
pub use self::frames::write_frame;

pub const FRAME_HEADER_BYTES: usize = 2;
pub const MIN_FRAME_PAYLOAD_BYTES: usize = 1;
// The actual payload bytes carried by one framed transport packet.
pub const MAX_FRAME_PAYLOAD_BYTES: usize = 65_536;
const TCP_CONNECT_TIMEOUT: Duration = Duration::from_secs(5);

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

pub struct TransportClient {
    endpoint: TransportEndpoint,
    state: Arc<Mutex<TransportState>>,
    last_disconnect_snapshot: Arc<Mutex<Option<TransportDiagnosticSnapshot>>>,
}

enum TransportState {
    Disconnected,
    Connected(Arc<ConnectedTransport>),
}

struct ConnectedTransport {
    shutdown_stream: Arc<TcpStream>,
    outbound: Arc<dyn Outbound>,
    incoming_rx: Mutex<Receiver<InboundEvent>>,
    diagnostics: Arc<TransportRuntimeDiagnostics>,
}

type InboundEvent = Result<Vec<u8>, TransportError>;

/// Outbound supplies the next complete payload for the I/O driver.
pub trait Outbound: Send + Sync {
    fn try_next(&self) -> Option<OutboundFrame>;
    fn is_closed(&self) -> bool;
    fn close(&self);
    fn attach_waker(&self, waker: Arc<Waker>);
    fn fill_diagnostics(&self, snapshot: &mut TransportDiagnosticSnapshot);
}

#[derive(Debug)]
pub struct OutboundFrame {
    pub payload: Vec<u8>,
    pub enqueued_micros: u64,
    pub priority: u8,
    pub completion: Option<Sender<()>>,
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

#[derive(Debug)]
pub enum TransportError {
    InvalidEndpoint,
    AlreadyConnected,
    NotConnected,
    ConnectionClosed,
    QueueTimeout,
    BufferTooSmall { provided: usize, required: usize },
    PayloadOutOfRange { size: usize },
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
    pub fn connect(&self, outbound: Arc<dyn Outbound>) -> Result<(), TransportError> {
        let stream = self.open_stream()?;
        self.connect_with_stream(stream, outbound)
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

    pub fn connect_with_stream(
        &self,
        stream: TcpStream,
        outbound: Arc<dyn Outbound>,
    ) -> Result<(), TransportError> {
        stream.set_nodelay(true).map_err(TransportError::Io)?;
        configure_stream_for_transport(&stream)?;
        let shutdown_stream = stream.try_clone().map_err(TransportError::Io)?;
        self.connect_with_io(stream, None, shutdown_stream, outbound)
    }

    pub(crate) fn connect_with_tls_stream(
        &self,
        tls_connection: ClientConnection,
        stream: TcpStream,
        outbound: Arc<dyn Outbound>,
    ) -> Result<(), TransportError> {
        stream.set_nodelay(true).map_err(TransportError::Io)?;
        configure_stream_for_transport(&stream)?;
        let shutdown_stream = stream.try_clone().map_err(TransportError::Io)?;
        self.connect_with_io(stream, Some(tls_connection), shutdown_stream, outbound)
    }

    fn connect_with_io(
        &self,
        stream: TcpStream,
        tls_connection: Option<ClientConnection>,
        shutdown_stream: TcpStream,
        outbound: Arc<dyn Outbound>,
    ) -> Result<(), TransportError> {
        let mut state = self.state.lock().expect("transport state poisoned");
        if matches!(&*state, TransportState::Connected(_)) {
            return Err(TransportError::AlreadyConnected);
        }
        let (incoming_tx, incoming_rx) = mpsc::channel();
        let capacity_stream = stream.try_clone().map_err(TransportError::Io)?;
        let diagnostics =
            io_driver::spawn(stream, tls_connection, incoming_tx, Arc::clone(&outbound))?;
        capacity::spawn_sampler(capacity_stream, Arc::downgrade(&diagnostics));

        *self
            .last_disconnect_snapshot
            .lock()
            .expect("transport diagnostic snapshot poisoned") = None;

        *state = TransportState::Connected(Arc::new(ConnectedTransport {
            shutdown_stream: Arc::new(shutdown_stream),
            outbound,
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

        connected.outbound.close();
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
        self.outbound.fill_diagnostics(&mut snapshot);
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
