use std::io;
use std::io::Read;
use std::io::Write;
use std::net::TcpStream;
use std::sync::Arc;
use std::sync::mpsc::Sender;
use std::thread;

use mio::Events;
use mio::Interest;
use mio::Poll;
use mio::Token;
use mio::Waker;
use mio::net::TcpStream as MioTcpStream;
use rustls::ClientConnection;

use super::FrameDecoder;
use super::InboundEvent;
use super::TransportError;
use super::WriterQueues;
use super::encode_frame;
use super::map_io_error_for_read;
use super::map_io_error_for_write;

const SOCKET_TOKEN: Token = Token(0);
const WAKE_TOKEN: Token = Token(1);
const READ_BUFFER_BYTES: usize = 8192;

pub(super) fn spawn(
    stream: TcpStream,
    tls_connection: Option<ClientConnection>,
    incoming_tx: Sender<InboundEvent>,
) -> Result<Arc<WriterQueues>, TransportError> {
    let mut poll = Poll::new().map_err(TransportError::Io)?;
    let mut socket = MioTcpStream::from_std(stream);
    poll.registry()
        .register(&mut socket, SOCKET_TOKEN, Interest::READABLE)
        .map_err(TransportError::Io)?;
    let wake = Arc::new(Waker::new(poll.registry(), WAKE_TOKEN).map_err(TransportError::Io)?);
    let outgoing = Arc::new(WriterQueues::new(wake));
    let worker_outgoing = Arc::clone(&outgoing);

    thread::Builder::new()
        .name("yumedisk-network-io".to_string())
        .spawn(move || {
            let mut driver = IoDriver::new(socket, tls_connection);
            let result = run_driver(&mut poll, &mut driver, &worker_outgoing, &incoming_tx);
            let was_closed = worker_outgoing.is_closed();
            worker_outgoing.close();
            if let Err(error) = result
                && !was_closed
            {
                let _ = incoming_tx.send(Err(error));
            }
        })
        .map_err(TransportError::Io)?;

    Ok(outgoing)
}

fn run_driver(
    poll: &mut Poll,
    driver: &mut IoDriver,
    outgoing: &WriterQueues,
    incoming_tx: &Sender<InboundEvent>,
) -> Result<(), TransportError> {
    let mut events = Events::with_capacity(16);
    loop {
        if outgoing.is_closed() {
            return Ok(());
        }

        // A completed frame may leave WRITABLE registered while the socket
        // remains writable. Drop that interest before selecting the next
        // frame, then add it back below so edge-triggered pollers are rearmed.
        driver.update_interest(poll)?;
        driver.prepare_next_frame(outgoing)?;
        driver.update_interest(poll)?;

        match poll.poll(&mut events, None) {
            Ok(()) => {}
            Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
            Err(error) => return Err(TransportError::Io(error)),
        }

        for event in events.iter() {
            if outgoing.is_closed() {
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
}

enum WireMode {
    Plain,
    Tls(Box<ClientConnection>),
}

struct PendingFrame {
    bytes: Vec<u8>,
    offset: usize,
}

impl IoDriver {
    fn new(socket: MioTcpStream, tls_connection: Option<ClientConnection>) -> Self {
        Self {
            socket,
            wire: match tls_connection {
                Some(connection) => WireMode::Tls(Box::new(connection)),
                None => WireMode::Plain,
            },
            decoder: FrameDecoder::default(),
            current_write: None,
            write_interest_enabled: false,
        }
    }

    fn prepare_next_frame(&mut self, outgoing: &WriterQueues) -> Result<(), TransportError> {
        if self.current_write.is_some() || self.has_tls_output() {
            return Ok(());
        }
        let Some(payload) = outgoing.try_recv_next() else {
            return Ok(());
        };
        self.current_write = Some(PendingFrame {
            bytes: encode_frame(&payload)?,
            offset: 0,
        });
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
        match &mut self.wire {
            WireMode::Plain => {
                Self::read_plaintext(&mut self.socket, &mut self.decoder, incoming_tx)
            }
            WireMode::Tls(connection) => {
                Self::read_tls(&mut self.socket, connection, &mut self.decoder, incoming_tx)
            }
        }
    }

    fn write_ready(&mut self) -> Result<(), TransportError> {
        match &mut self.wire {
            WireMode::Plain => Self::write_plaintext(&mut self.socket, &mut self.current_write),
            WireMode::Tls(connection) => {
                Self::write_tls(&mut self.socket, connection, &mut self.current_write)
            }
        }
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
    ) -> Result<bool, TransportError> {
        let mut buffer = [0u8; READ_BUFFER_BYTES];
        loop {
            match socket.read(&mut buffer) {
                Ok(0) => return Err(TransportError::ConnectionClosed),
                Ok(read) => {
                    if !decode_and_send(decoder, &buffer[..read], incoming_tx)? {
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
    ) -> Result<bool, TransportError> {
        loop {
            match connection.read_tls(socket) {
                Ok(0) => return Err(TransportError::ConnectionClosed),
                Ok(_) => {
                    let state = connection.process_new_packets().map_err(|error| {
                        TransportError::Io(io::Error::new(
                            io::ErrorKind::InvalidData,
                            format!("tls-record: {error}"),
                        ))
                    })?;
                    if !drain_tls_plaintext(connection, decoder, incoming_tx)? {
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
    ) -> Result<(), TransportError> {
        let Some(frame) = current_write.as_mut() else {
            return Ok(());
        };
        while frame.offset < frame.bytes.len() {
            match socket.write(&frame.bytes[frame.offset..]) {
                Ok(0) => {
                    return Err(map_io_error_for_write(io::Error::from(
                        io::ErrorKind::WriteZero,
                    )));
                }
                Ok(written) => frame.offset += written,
                Err(error) if error.kind() == io::ErrorKind::WouldBlock => return Ok(()),
                Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
                Err(error) => return Err(map_io_error_for_write(error)),
            }
        }
        *current_write = None;
        Ok(())
    }

    fn write_tls(
        socket: &mut MioTcpStream,
        connection: &mut ClientConnection,
        current_write: &mut Option<PendingFrame>,
    ) -> Result<(), TransportError> {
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

            if connection.wants_write() && !drain_tls_output(socket, connection)? {
                return Ok(());
            }

            let frame_complete = current_write
                .as_ref()
                .map(|frame| frame.offset == frame.bytes.len())
                .unwrap_or(false);
            if frame_complete && !connection.wants_write() {
                *current_write = None;
                return Ok(());
            }
            if current_write.is_none() || (!accepted_plaintext && !connection.wants_write()) {
                return Ok(());
            }
        }
    }
}

fn drain_tls_output(
    socket: &mut MioTcpStream,
    connection: &mut ClientConnection,
) -> Result<bool, TransportError> {
    while connection.wants_write() {
        match connection.write_tls(socket) {
            Ok(0) => {
                return Err(map_io_error_for_write(io::Error::from(
                    io::ErrorKind::WriteZero,
                )));
            }
            Ok(_) => {}
            Err(error) if error.kind() == io::ErrorKind::WouldBlock => return Ok(false),
            Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
            Err(error) => return Err(map_io_error_for_write(error)),
        }
    }
    Ok(true)
}

fn drain_tls_plaintext(
    connection: &mut ClientConnection,
    decoder: &mut FrameDecoder,
    incoming_tx: &Sender<InboundEvent>,
) -> Result<bool, TransportError> {
    let mut buffer = [0u8; READ_BUFFER_BYTES];
    loop {
        match connection.reader().read(&mut buffer) {
            Ok(0) => return Ok(true),
            Ok(read) => {
                if !decode_and_send(decoder, &buffer[..read], incoming_tx)? {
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
) -> Result<bool, TransportError> {
    for frame in decoder.push(bytes)? {
        if incoming_tx.send(Ok(frame)).is_err() {
            return Ok(false);
        }
    }
    Ok(true)
}
