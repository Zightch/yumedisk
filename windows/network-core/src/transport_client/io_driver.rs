use std::io;
use std::io::Read;
use std::io::Write;
use std::net::TcpStream;
use std::sync::Arc;
use std::sync::atomic::Ordering;
use std::sync::mpsc::Sender;
use std::thread;
use std::time::Instant;

use mio::Events;
use mio::Interest;
use mio::Poll;
use mio::Token;
use mio::Waker;
use mio::net::TcpStream as MioTcpStream;
use rustls::ClientConnection;

use super::InboundEvent;
use super::Outbound;
use super::TransportError;
use super::TransportRuntimeDiagnostics;
use super::bandwidth::BandwidthEstimator;
use super::frames::FrameDecoder;
use super::frames::encode_frame;
use super::map_io_error_for_read;
use super::map_io_error_for_write;
use crate::diagnostics::monotonic_micros;

const SOCKET_TOKEN: Token = Token(0);
const WAKE_TOKEN: Token = Token(1);
const READ_BUFFER_BYTES: usize = 8192;

pub(super) fn spawn(
    stream: TcpStream,
    tls_connection: Option<ClientConnection>,
    incoming_tx: Sender<InboundEvent>,
    outbound: Arc<dyn Outbound>,
) -> Result<Arc<TransportRuntimeDiagnostics>, TransportError> {
    let mut poll = Poll::new().map_err(TransportError::Io)?;
    let mut socket = MioTcpStream::from_std(stream);
    poll.registry()
        .register(&mut socket, SOCKET_TOKEN, Interest::READABLE)
        .map_err(TransportError::Io)?;
    let wake = Arc::new(Waker::new(poll.registry(), WAKE_TOKEN).map_err(TransportError::Io)?);
    outbound.attach_waker(wake);
    let worker_outbound = Arc::clone(&outbound);
    let diagnostics = Arc::new(TransportRuntimeDiagnostics::default());
    let worker_diagnostics = Arc::clone(&diagnostics);

    thread::Builder::new()
        .name("yumedisk-network-io".to_string())
        .spawn(move || {
            worker_diagnostics.driver_state.store(1, Ordering::Release);
            let mut driver = IoDriver::new(socket, tls_connection, worker_diagnostics.clone());
            let result = run_driver(
                &mut poll,
                &mut driver,
                worker_outbound.as_ref(),
                &incoming_tx,
            );
            let was_closed = worker_outbound.is_closed();
            worker_outbound.close();
            match result {
                Ok(()) => worker_diagnostics.driver_state.store(2, Ordering::Release),
                Err(error) => {
                    worker_diagnostics.driver_state.store(3, Ordering::Release);
                    if !was_closed {
                        worker_diagnostics
                            .inbound_pending
                            .fetch_add(1, Ordering::AcqRel);
                        if incoming_tx.send(Err(error)).is_err() {
                            worker_diagnostics
                                .inbound_pending
                                .fetch_sub(1, Ordering::AcqRel);
                        }
                    }
                }
            }
        })
        .map_err(TransportError::Io)?;

    Ok(diagnostics)
}

fn run_driver(
    poll: &mut Poll,
    driver: &mut IoDriver,
    outbound: &dyn Outbound,
    incoming_tx: &Sender<InboundEvent>,
) -> Result<(), TransportError> {
    let mut events = Events::with_capacity(16);
    loop {
        if outbound.is_closed() {
            return Ok(());
        }

        // A completed frame may leave WRITABLE registered while the socket
        // remains writable. Drop that interest before selecting the next
        // frame, then add it back below so edge-triggered pollers are rearmed.
        driver.update_interest(poll)?;
        driver.prepare_next_frame(outbound)?;
        driver.update_interest(poll)?;

        match poll.poll(&mut events, None) {
            Ok(()) => {}
            Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
            Err(error) => return Err(TransportError::Io(error)),
        }

        for event in events.iter() {
            if outbound.is_closed() {
                return Ok(());
            }

            match event.token() {
                WAKE_TOKEN => {}
                SOCKET_TOKEN => {
                    if event.is_readable() && !driver.read_ready(incoming_tx)? {
                        return Ok(());
                    }
                    if event.is_writable() {
                        driver.write_ready()?;
                    }
                    if event.is_error() {
                        driver.check_socket_error()?;
                    }
                }
                _ => {}
            }
        }
    }
}

struct IoDriver {
    socket: MioTcpStream,
    wire: WireMode,
    decoder: FrameDecoder,
    current_write: Option<PendingFrame>,
    write_interest_enabled: bool,
    bandwidth: BandwidthEstimator,
    diagnostics: Arc<TransportRuntimeDiagnostics>,
}

enum WireMode {
    Plain,
    Tls(Box<ClientConnection>),
}

struct PendingFrame {
    bytes: Vec<u8>,
    offset: usize,
    enqueued_micros: u64,
    priority: u8,
    completion: Option<Sender<()>>,
}

impl IoDriver {
    fn new(
        socket: MioTcpStream,
        tls_connection: Option<ClientConnection>,
        diagnostics: Arc<TransportRuntimeDiagnostics>,
    ) -> Self {
        Self {
            socket,
            wire: match tls_connection {
                Some(connection) => WireMode::Tls(Box::new(connection)),
                None => WireMode::Plain,
            },
            decoder: FrameDecoder::default(),
            current_write: None,
            write_interest_enabled: false,
            bandwidth: BandwidthEstimator::new(),
            diagnostics,
        }
    }

    fn prepare_next_frame(&mut self, outbound: &dyn Outbound) -> Result<(), TransportError> {
        if self.current_write.is_some() || self.has_tls_output() {
            return Ok(());
        }
        let Some(frame) = outbound.try_next() else {
            return Ok(());
        };
        self.current_write = Some(PendingFrame {
            bytes: encode_frame(&frame.payload)?,
            offset: 0,
            enqueued_micros: frame.enqueued_micros,
            priority: frame.priority,
            completion: frame.completion,
        });
        self.publish_write_state();
        Ok(())
    }

    fn update_interest(&mut self, poll: &Poll) -> Result<(), TransportError> {
        let needs_write = self.current_write.is_some() || self.has_tls_output();
        if needs_write == self.write_interest_enabled {
            return Ok(());
        }
        let interest = if needs_write {
            Interest::READABLE.add(Interest::WRITABLE)
        } else {
            Interest::READABLE
        };
        poll.registry()
            .reregister(&mut self.socket, SOCKET_TOKEN, interest)
            .map_err(TransportError::Io)?;
        self.write_interest_enabled = needs_write;
        Ok(())
    }

    fn read_ready(&mut self, incoming_tx: &Sender<InboundEvent>) -> Result<bool, TransportError> {
        let result = match &mut self.wire {
            WireMode::Plain => Self::read_plaintext(
                &mut self.socket,
                &mut self.decoder,
                incoming_tx,
                &self.diagnostics,
            ),
            WireMode::Tls(connection) => Self::read_tls(
                &mut self.socket,
                connection,
                &mut self.decoder,
                incoming_tx,
                &self.diagnostics,
            ),
        };
        self.diagnostics.decoder_buffered_bytes.store(
            u64::try_from(self.decoder.buffered.len()).unwrap_or(u64::MAX),
            Ordering::Release,
        );
        result
    }

    fn write_ready(&mut self) -> Result<(), TransportError> {
        let start = Instant::now();
        let result = match &mut self.wire {
            WireMode::Plain => Self::write_plaintext(&mut self.socket, &mut self.current_write),
            WireMode::Tls(connection) => {
                Self::write_tls(&mut self.socket, connection, &mut self.current_write)
            }
        };
        let written = result?;
        let elapsed_ns = i64::try_from(start.elapsed().as_nanos()).unwrap_or(i64::MAX);
        self.bandwidth.observe(written, elapsed_ns);
        self.publish_bandwidth();
        self.publish_write_state();
        Ok(())
    }

    fn has_tls_output(&self) -> bool {
        match &self.wire {
            WireMode::Plain => false,
            WireMode::Tls(connection) => connection.wants_write(),
        }
    }

    fn check_socket_error(&self) -> Result<(), TransportError> {
        let Some(error) = self.socket.take_error().map_err(TransportError::Io)? else {
            return Ok(());
        };
        Err(map_io_error_for_read(error))
    }

    fn read_plaintext(
        socket: &mut MioTcpStream,
        decoder: &mut FrameDecoder,
        incoming_tx: &Sender<InboundEvent>,
        diagnostics: &TransportRuntimeDiagnostics,
    ) -> Result<bool, TransportError> {
        let mut buffer = [0u8; READ_BUFFER_BYTES];
        loop {
            match socket.read(&mut buffer) {
                Ok(0) => return Err(TransportError::ConnectionClosed),
                Ok(read) => {
                    diagnostics
                        .last_read_progress_micros
                        .store(monotonic_micros(), Ordering::Release);
                    if !decode_and_send(decoder, &buffer[..read], incoming_tx, diagnostics)? {
                        return Ok(false);
                    }
                }
                Err(error) if error.kind() == io::ErrorKind::WouldBlock => return Ok(true),
                Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
                Err(error) => return Err(map_io_error_for_read(error)),
            }
        }
    }

    fn read_tls(
        socket: &mut MioTcpStream,
        connection: &mut ClientConnection,
        decoder: &mut FrameDecoder,
        incoming_tx: &Sender<InboundEvent>,
        diagnostics: &TransportRuntimeDiagnostics,
    ) -> Result<bool, TransportError> {
        loop {
            match connection.read_tls(socket) {
                Ok(0) => return Err(TransportError::ConnectionClosed),
                Ok(_) => {
                    diagnostics
                        .last_read_progress_micros
                        .store(monotonic_micros(), Ordering::Release);
                    let state = connection.process_new_packets().map_err(|error| {
                        TransportError::Io(io::Error::new(
                            io::ErrorKind::InvalidData,
                            format!("tls-record: {error}"),
                        ))
                    })?;
                    if !drain_tls_plaintext(connection, decoder, incoming_tx, diagnostics)? {
                        return Ok(false);
                    }
                    if state.peer_has_closed() {
                        return Err(TransportError::ConnectionClosed);
                    }
                }
                Err(error) if error.kind() == io::ErrorKind::WouldBlock => return Ok(true),
                Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
                Err(error) => return Err(map_io_error_for_read(error)),
            }
        }
    }

    fn write_plaintext(
        socket: &mut MioTcpStream,
        current_write: &mut Option<PendingFrame>,
    ) -> Result<usize, TransportError> {
        let Some(frame) = current_write.as_mut() else {
            return Ok(0);
        };
        let mut written_total = 0usize;
        while frame.offset < frame.bytes.len() {
            match socket.write(&frame.bytes[frame.offset..]) {
                Ok(0) => {
                    return Err(map_io_error_for_write(io::Error::from(
                        io::ErrorKind::WriteZero,
                    )));
                }
                Ok(written) => {
                    frame.offset += written;
                    written_total += written;
                }
                Err(error) if error.kind() == io::ErrorKind::WouldBlock => {
                    return Ok(written_total);
                }
                Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
                Err(error) => return Err(map_io_error_for_write(error)),
            }
        }
        if let Some(frame) = current_write.take()
            && let Some(completion) = frame.completion
        {
            let _ = completion.send(());
        }
        Ok(written_total)
    }

    fn write_tls(
        socket: &mut MioTcpStream,
        connection: &mut ClientConnection,
        current_write: &mut Option<PendingFrame>,
    ) -> Result<usize, TransportError> {
        let mut written_total = 0usize;
        loop {
            let mut accepted_plaintext = false;
            if let Some(frame) = current_write.as_mut()
                && frame.offset < frame.bytes.len()
            {
                match connection.writer().write(&frame.bytes[frame.offset..]) {
                    Ok(0) => {
                        return Err(map_io_error_for_write(io::Error::from(
                            io::ErrorKind::WriteZero,
                        )));
                    }
                    Ok(written) => {
                        frame.offset += written;
                        accepted_plaintext = true;
                    }
                    Err(error) if error.kind() == io::ErrorKind::WouldBlock => {}
                    Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
                    Err(error) => return Err(map_io_error_for_write(error)),
                }
            }

            if connection.wants_write() {
                let (progress, written) = drain_tls_output(socket, connection)?;
                written_total += written;
                if !progress {
                    return Ok(written_total);
                }
            }

            let frame_complete = current_write
                .as_ref()
                .map(|frame| frame.offset == frame.bytes.len())
                .unwrap_or(false);
            if frame_complete && !connection.wants_write() {
                if let Some(frame) = current_write.take()
                    && let Some(completion) = frame.completion
                {
                    let _ = completion.send(());
                }
                return Ok(written_total);
            }
            if current_write.is_none() || (!accepted_plaintext && !connection.wants_write()) {
                return Ok(written_total);
            }
        }
    }

    fn publish_bandwidth(&self) {
        let kbps = (self.bandwidth.gbps() * 1_000_000.0).max(0.0) as u64;
        self.diagnostics
            .bandwidth_kbps
            .store(kbps, Ordering::Release);
    }

    fn publish_write_state(&self) {
        if let Some(frame) = self.current_write.as_ref() {
            self.diagnostics
                .current_frame_priority
                .store(frame.priority, Ordering::Release);
            self.diagnostics.current_frame_length.store(
                u64::try_from(frame.bytes.len()).unwrap_or(u64::MAX),
                Ordering::Release,
            );
            self.diagnostics.current_frame_sent.store(
                u64::try_from(frame.offset).unwrap_or(u64::MAX),
                Ordering::Release,
            );
            self.diagnostics
                .current_frame_enqueued_micros
                .store(frame.enqueued_micros, Ordering::Release);
            self.diagnostics
                .last_write_progress_micros
                .store(monotonic_micros(), Ordering::Release);
        } else {
            self.diagnostics
                .current_frame_priority
                .store(0, Ordering::Release);
            self.diagnostics
                .current_frame_length
                .store(0, Ordering::Release);
            self.diagnostics
                .current_frame_sent
                .store(0, Ordering::Release);
            self.diagnostics
                .current_frame_enqueued_micros
                .store(0, Ordering::Release);
        }
        self.diagnostics
            .tls_output_pending
            .store(self.has_tls_output(), Ordering::Release);
    }
}

fn drain_tls_output(
    socket: &mut MioTcpStream,
    connection: &mut ClientConnection,
) -> Result<(bool, usize), TransportError> {
    let mut written_total = 0usize;
    while connection.wants_write() {
        match connection.write_tls(socket) {
            Ok(0) => {
                return Err(map_io_error_for_write(io::Error::from(
                    io::ErrorKind::WriteZero,
                )));
            }
            Ok(written) => written_total += written,
            Err(error) if error.kind() == io::ErrorKind::WouldBlock => {
                return Ok((false, written_total));
            }
            Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
            Err(error) => return Err(map_io_error_for_write(error)),
        }
    }
    Ok((true, written_total))
}

fn drain_tls_plaintext(
    connection: &mut ClientConnection,
    decoder: &mut FrameDecoder,
    incoming_tx: &Sender<InboundEvent>,
    diagnostics: &TransportRuntimeDiagnostics,
) -> Result<bool, TransportError> {
    let mut buffer = [0u8; READ_BUFFER_BYTES];
    loop {
        match connection.reader().read(&mut buffer) {
            Ok(0) => return Ok(true),
            Ok(read) => {
                if !decode_and_send(decoder, &buffer[..read], incoming_tx, diagnostics)? {
                    return Ok(false);
                }
            }
            Err(error) if error.kind() == io::ErrorKind::WouldBlock => return Ok(true),
            Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
            Err(error) => return Err(map_io_error_for_read(error)),
        }
    }
}

fn decode_and_send(
    decoder: &mut FrameDecoder,
    bytes: &[u8],
    incoming_tx: &Sender<InboundEvent>,
    diagnostics: &TransportRuntimeDiagnostics,
) -> Result<bool, TransportError> {
    for frame in decoder.push(bytes)? {
        diagnostics.inbound_pending.fetch_add(1, Ordering::AcqRel);
        if incoming_tx.send(Ok(frame)).is_err() {
            diagnostics.inbound_pending.fetch_sub(1, Ordering::AcqRel);
            return Ok(false);
        }
    }
    Ok(true)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::net::TcpListener;
    use std::time::Duration;

    #[test]
    fn write_ready_publishes_bandwidth() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener");
        let address = listener.local_addr().expect("listener address");
        let handle = thread::spawn(move || {
            let (stream, _) = listener.accept().expect("accept");
            thread::sleep(Duration::from_millis(200));
            drop(stream);
        });

        let stream = TcpStream::connect(address).expect("connect");
        stream.set_nonblocking(true).expect("nonblocking");
        let socket = MioTcpStream::from_std(stream);
        let diagnostics = Arc::new(TransportRuntimeDiagnostics::default());
        let mut driver = IoDriver::new(socket, None, Arc::clone(&diagnostics));
        driver.current_write = Some(PendingFrame {
            bytes: vec![0u8; 32 * 1024],
            offset: 0,
            enqueued_micros: 0,
            priority: 0,
            completion: None,
        });

        driver.write_ready().expect("write");
        assert!(diagnostics.bandwidth_kbps.load(Ordering::Acquire) > 0);
        handle.join().expect("listener thread");
    }
}
