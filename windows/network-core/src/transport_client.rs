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
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::mpsc;
use std::sync::mpsc::Receiver;
use std::thread;
use std::time::Duration;

use super::protocol_client::ClientOperationCode;
use super::protocol_client::FLAG_NOTICE;
use super::protocol_client::FLAG_RESPONSE;
use super::protocol_client::parse_header;
use super::trace;

pub const FRAME_HEADER_BYTES: usize = 2;
pub const MIN_FRAME_PAYLOAD_BYTES: usize = 1;
// The actual payload bytes carried by one framed transport packet.
pub const MAX_FRAME_PAYLOAD_BYTES: usize = 65_536;
const OUTBOUND_QUEUE_CAPACITY: usize = 64;
const URGENT_QUEUE_CAPACITY: usize = 16;
const TCP_CONNECT_TIMEOUT: Duration = Duration::from_secs(5);
static NEXT_TRACE_CONNECTION_ID: AtomicU64 = AtomicU64::new(1);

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
    trace_connection_id: u64,
}

#[derive(Debug)]
enum TransportState {
    Disconnected,
    Connected(Arc<ConnectedTransport>),
}

#[derive(Debug)]
struct ConnectedTransport {
    stream: Arc<TcpStream>,
    outgoing: Arc<WriterQueues>,
    incoming_rx: Mutex<Receiver<InboundEvent>>,
}

type InboundEvent = Result<Vec<u8>, TransportError>;

#[derive(Debug)]
struct WriterQueues {
    state: Mutex<WriterQueueState>,
    ready: Condvar,
}

#[derive(Debug, Default)]
struct WriterQueueState {
    urgent: VecDeque<Vec<u8>>,
    normal: VecDeque<Vec<u8>>,
    closed: bool,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum QueuePriority {
    Urgent,
    Normal,
}

#[derive(Debug)]
pub enum TransportError {
    InvalidEndpoint,
    AlreadyConnected,
    NotConnected,
    ConnectionClosed,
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
            trace_connection_id: next_trace_connection_id(),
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
        let mut state = self.state.lock().expect("transport state poisoned");
        if matches!(&*state, TransportState::Connected(_)) {
            return Err(TransportError::AlreadyConnected);
        }
        let stream = Arc::new(stream);
        let outgoing = Arc::new(WriterQueues::new());
        let (incoming_tx, incoming_rx) = mpsc::channel();

        spawn_reader_loop(
            Arc::clone(&stream),
            Arc::clone(&outgoing),
            incoming_tx.clone(),
            self.trace_connection_id,
        );
        spawn_writer_loop(
            Arc::clone(&stream),
            Arc::clone(&outgoing),
            incoming_tx,
            self.trace_connection_id,
        );

        *state = TransportState::Connected(Arc::new(ConnectedTransport {
            stream,
            outgoing,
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

    pub(crate) fn trace_connection_id(&self) -> u64 {
        self.trace_connection_id
    }

    pub fn send_payload(&self, payload: Vec<u8>) -> Result<(), TransportError> {
        validate_payload_size(payload.len())?;
        self.enqueue_payload(QueuePriority::Normal, payload)
    }

    pub fn send_urgent_control(&self, payload: Vec<u8>) -> Result<(), TransportError> {
        validate_payload_size(payload.len())?;
        validate_urgent_control_payload(&payload)?;
        self.enqueue_payload(QueuePriority::Urgent, payload)
    }

    pub fn recv_payload(&self) -> Result<Vec<u8>, TransportError> {
        let connected = self.connected_state()?;
        let receiver = connected
            .incoming_rx
            .lock()
            .expect("transport incoming receiver poisoned");

        match receiver.recv() {
            Ok(Ok(payload)) => Ok(payload),
            Ok(Err(error)) => {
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
            .stream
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
        let mut state = self.state.lock().expect("transport state poisoned");
        *state = TransportState::Disconnected;
    }

    fn enqueue_payload(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
    ) -> Result<(), TransportError> {
        let connected = self.connected_state()?;
        connected
            .outgoing
            .enqueue(priority, payload, self.trace_connection_id)
            .map_err(|error| {
                if matches!(error, TransportError::ConnectionClosed) {
                    self.mark_disconnected();
                }
                error
            })
    }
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
    validate_payload_size(payload.len())?;

    let header = u16::try_from(payload.len() - 1)
        .expect("payload length already validated")
        .to_be_bytes();

    writer.write_all(&header).map_err(map_io_error_for_write)?;
    writer.write_all(payload).map_err(map_io_error_for_write)?;
    writer.flush().map_err(map_io_error_for_write)
}

fn spawn_reader_loop(
    stream: Arc<TcpStream>,
    outgoing: Arc<WriterQueues>,
    incoming_tx: mpsc::Sender<InboundEvent>,
    trace_connection_id: u64,
) {
    thread::spawn(move || {
        let mut reader = &*stream;
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        loop {
            match read_frame_into(&mut reader, &mut buffer) {
                Ok(payload) => {
                    trace::observe_payload(
                        "transport_reader",
                        "frame_received",
                        trace_connection_id,
                        "",
                        "inbound",
                        payload,
                    );
                    if incoming_tx.send(Ok(payload.to_vec())).is_err() {
                        return;
                    }
                }
                Err(error) => {
                    outgoing.close();
                    let _ = incoming_tx.send(Err(error));
                    return;
                }
            }
        }
    });
}

fn spawn_writer_loop(
    stream: Arc<TcpStream>,
    outgoing: Arc<WriterQueues>,
    incoming_tx: mpsc::Sender<InboundEvent>,
    trace_connection_id: u64,
) {
    thread::spawn(move || {
        let mut writer = &*stream;

        while let Some((payload, queue_name)) = outgoing.recv_next(trace_connection_id) {
            trace::observe_payload(
                "transport_writer",
                "send_started",
                trace_connection_id,
                queue_name,
                "outbound",
                &payload,
            );
            if let Err(error) = write_frame(&mut writer, &payload) {
                outgoing.close();
                let _ = incoming_tx.send(Err(error));
                return;
            }
            trace::observe_payload(
                "transport_writer",
                "send_finished",
                trace_connection_id,
                queue_name,
                "outbound",
                &payload,
            );
        }
    });
}

impl WriterQueues {
    fn new() -> Self {
        Self {
            state: Mutex::new(WriterQueueState::default()),
            ready: Condvar::new(),
        }
    }

    fn enqueue(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
        trace_connection_id: u64,
    ) -> Result<(), TransportError> {
        let mut state = self.state.lock().expect("writer queue poisoned");
        loop {
            if state.closed {
                return Err(TransportError::ConnectionClosed);
            }

            let queue_len = match priority {
                QueuePriority::Urgent => state.urgent.len(),
                QueuePriority::Normal => state.normal.len(),
            };
            let capacity = match priority {
                QueuePriority::Urgent => URGENT_QUEUE_CAPACITY,
                QueuePriority::Normal => OUTBOUND_QUEUE_CAPACITY,
            };
            if queue_len < capacity {
                let queue_name = match priority {
                    QueuePriority::Urgent => "urgent",
                    QueuePriority::Normal => "normal",
                };
                match priority {
                    QueuePriority::Urgent => state.urgent.push_back(payload),
                    QueuePriority::Normal => state.normal.push_back(payload),
                }
                self.ready.notify_all();
                let payload_ref = match priority {
                    QueuePriority::Urgent => {
                        state.urgent.back().expect("urgent queue entry should exist")
                    }
                    QueuePriority::Normal => {
                        state.normal.back().expect("normal queue entry should exist")
                    }
                }
                .clone();
                drop(state);
                trace::observe_payload(
                    "transport_writer",
                    "queue_entered",
                    trace_connection_id,
                    queue_name,
                    "outbound",
                    &payload_ref,
                );
                return Ok(());
            }

            state = self.ready.wait(state).expect("writer queue poisoned");
        }
    }

    fn recv_next(&self, trace_connection_id: u64) -> Option<(Vec<u8>, &'static str)> {
        let mut state = self.state.lock().expect("writer queue poisoned");
        loop {
            if let Some(payload) = state.urgent.pop_front() {
                self.ready.notify_all();
                drop(state);
                trace::observe_payload(
                    "transport_writer",
                    "frame_selected",
                    trace_connection_id,
                    "urgent",
                    "outbound",
                    &payload,
                );
                return Some((payload, "urgent"));
            }
            if let Some(payload) = state.normal.pop_front() {
                self.ready.notify_all();
                drop(state);
                trace::observe_payload(
                    "transport_writer",
                    "frame_selected",
                    trace_connection_id,
                    "normal",
                    "outbound",
                    &payload,
                );
                return Some((payload, "normal"));
            }
            if state.closed {
                return None;
            }
            state = self.ready.wait(state).expect("writer queue poisoned");
        }
    }

    fn close(&self) {
        let mut state = self.state.lock().expect("writer queue poisoned");
        if state.closed {
            return;
        }
        state.closed = true;
        state.urgent.clear();
        state.normal.clear();
        self.ready.notify_all();
    }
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

fn next_trace_connection_id() -> u64 {
    loop {
        let id = NEXT_TRACE_CONNECTION_ID.fetch_add(1, Ordering::Relaxed);
        if id != 0 {
            return id;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::MAX_FRAME_PAYLOAD_BYTES;
    use super::QueuePriority;
    use super::TransportClient;
    use super::TransportEndpoint;
    use super::TransportError;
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
    use std::io::Cursor;
    use std::net::TcpListener;
    use std::thread;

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
            .enqueue(QueuePriority::Normal, b"first".to_vec(), 1)
            .expect("enqueue first");
        queues
            .enqueue(QueuePriority::Normal, b"second".to_vec(), 1)
            .expect("enqueue second");

        assert_eq!(queues.recv_next(1).expect("first payload").0, b"first");
        assert_eq!(queues.recv_next(1).expect("second payload").0, b"second");
    }

    #[test]
    fn writer_queues_prioritize_urgent_after_current_frame() {
        let queues = WriterQueues::new();
        queues
            .enqueue(QueuePriority::Normal, b"normal-one".to_vec(), 1)
            .expect("enqueue first normal");

        assert_eq!(queues.recv_next(1).expect("current frame").0, b"normal-one");

        queues
            .enqueue(QueuePriority::Normal, b"normal-two".to_vec(), 1)
            .expect("enqueue second normal");
        queues
            .enqueue(
                QueuePriority::Urgent,
                build_payload(ClientOperationCode::ConnHeartbeat, 0),
                1,
            )
            .expect("enqueue urgent control");

        let urgent = queues.recv_next(1).expect("urgent payload").0;
        let urgent_header =
            crate::network::parse_request_header(&urgent).expect("parse urgent control");
        assert_eq!(urgent_header.op_code, ClientOperationCode::ConnHeartbeat);
        assert_eq!(queues.recv_next(1).expect("remaining normal").0, b"normal-two");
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
