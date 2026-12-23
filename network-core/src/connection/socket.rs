//! The sole socket owner. Framing, TLS buffers and heartbeat scheduling.
use super::{Connection, CurrentFrame, TOKEN_SOCKET};
use crate::{NetworkDisconnectReason, protocol, transport::FrameDecoder};
use mio::{Events, Poll, net::TcpStream as MioTcpStream};
use rustls::client::ClientConnection;
use std::{
    io::{self, Read, Write},
    sync::{Arc, atomic::Ordering, mpsc},
    time::{Duration, Instant},
};

pub(super) fn io_loop(
    connection: Arc<Connection>,
    mut poll: Poll,
    mut socket: MioTcpStream,
    mut tls: Option<ClientConnection>,
    dispatch_tx: mpsc::Sender<Vec<u8>>,
) {
    let mut decoder = FrameDecoder::new();
    let mut events = Events::with_capacity(64);
    let mut current: Option<CurrentFrame> = None;
    let mut next_heartbeat = Instant::now() + connection.config.heartbeat_interval;

    if poll
        .registry()
        .register(
            &mut socket,
            TOKEN_SOCKET,
            mio::Interest::READABLE | mio::Interest::WRITABLE,
        )
        .is_err()
    {
        connection.fail(NetworkDisconnectReason::Transport, "register socket failed");
        return;
    }

    loop {
        if !connection.is_alive() {
            break;
        }
        let now = Instant::now();
        let (heartbeat_due, heartbeat_expired) = {
            let state = connection.state.lock().unwrap_or_else(|e| e.into_inner());
            (
                state.heartbeat_request_id == 0 && now >= next_heartbeat,
                state
                    .heartbeat_deadline
                    .is_some_and(|deadline| now >= deadline),
            )
        };
        if heartbeat_expired {
            connection.fail(
                NetworkDisconnectReason::HeartbeatTimeout,
                "conn heartbeat timed out",
            );
            break;
        }
        if heartbeat_due {
            let request_id = connection.allocate_request_id();
            let payload = protocol::build_request(protocol::OP_CONN_HEARTBEAT, 0, request_id, &[]);
            connection.enqueue_heartbeat(request_id, payload);
            next_heartbeat = now + connection.config.heartbeat_interval;
        }

        #[cfg(feature = "test-support")]
        let write_paused = connection
            .config
            .write_pause
            .as_ref()
            .is_some_and(|flag| flag.load(Ordering::Acquire));
        #[cfg(not(feature = "test-support"))]
        let write_paused = false;

        if current.is_none() && !write_paused {
            let next = {
                let mut queues = connection.queues.lock().unwrap_or_else(|e| e.into_inner());
                queues.pop_next()
            };
            if let Some(frame) = next {
                connection.queue_cv.notify_all();
                let priority = frame.priority as u8;
                current = Some(CurrentFrame {
                    frame: frame.frame,
                    sent: 0,
                    completion: frame.completion,
                });
                let mut metrics = connection.metrics.lock().unwrap_or_else(|e| e.into_inner());
                metrics.current_frame_priority = priority;
                metrics.current_frame_length =
                    current.as_ref().map(|f| f.frame.len() as u64).unwrap_or(0);
                metrics.current_frame_sent = 0;
                metrics.current_frame_started = Some(Instant::now());
            } else {
                let mut metrics = connection.metrics.lock().unwrap_or_else(|e| e.into_inner());
                metrics.current_frame_priority = 0;
                metrics.current_frame_length = 0;
                metrics.current_frame_sent = 0;
                metrics.current_frame_started = None;
            }
        }

        if !write_paused {
            let write_result = pump_write(&connection, &mut socket, &mut tls, &mut current);
            match write_result {
                Ok(()) => {}
                Err((reason, detail)) => {
                    connection.fail(reason, &detail);
                    break;
                }
            }
        }

        let timeout = compute_poll_timeout(
            &connection,
            next_heartbeat,
            current.is_none() && !write_paused,
        );
        match poll.poll(&mut events, Some(timeout)) {
            Ok(()) => {
                connection
                    .queue_wake_pending
                    .store(false, Ordering::Release);
                let mut readable = false;
                let mut writable = false;
                for event in &events {
                    if event.token() == TOKEN_SOCKET {
                        readable |= event.is_readable();
                        writable |= event.is_writable();
                    }
                }
                if readable
                    && let Err((reason, detail)) = pump_read(
                        &connection,
                        &mut socket,
                        &mut tls,
                        &mut decoder,
                        &dispatch_tx,
                    )
                {
                    connection.fail(reason, &detail);
                    break;
                }
                if writable
                    && !write_paused
                    && let Err((reason, detail)) =
                        pump_write(&connection, &mut socket, &mut tls, &mut current)
                {
                    connection.fail(reason, &detail);
                    break;
                }
            }
            Err(error) if error.kind() == io::ErrorKind::Interrupted => {}
            Err(error) => {
                connection.fail(
                    NetworkDisconnectReason::ReadinessError,
                    &format!("poll failed: {error}"),
                );
                break;
            }
        }
        if !write_paused
            && tls.as_mut().is_some_and(|tls| tls.wants_write())
            && let Err((reason, detail)) =
                pump_write(&connection, &mut socket, &mut tls, &mut current)
        {
            connection.fail(reason, &detail);
            break;
        }
    }
    {
        let mut metrics = connection.metrics.lock().unwrap_or_else(|e| e.into_inner());
        metrics.connected = false;
        metrics.driver_state = 1;
        metrics.decoder_buffered_bytes = decoder.buffered_bytes() as u64;
        metrics.tls_output_pending = tls.as_ref().is_some_and(|tls| tls.wants_write());
    }
    connection.close_queues();
    connection.closed.store(true, Ordering::Release);
}

fn compute_poll_timeout(
    connection: &Connection,
    next_heartbeat: Instant,
    can_start_frame: bool,
) -> Duration {
    // Queued work cannot make progress while the socket is blocked on the current frame.
    if can_start_frame
        && connection
            .queues
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .len()
            != (0, 0, 0)
    {
        return Duration::ZERO;
    }
    let state = connection.state.lock().unwrap_or_else(|e| e.into_inner());
    state
        .heartbeat_deadline
        .unwrap_or(next_heartbeat)
        .saturating_duration_since(Instant::now())
        .min(Duration::from_millis(100))
}

fn pump_read(
    connection: &Arc<Connection>,
    socket: &mut MioTcpStream,
    tls: &mut Option<ClientConnection>,
    decoder: &mut FrameDecoder,
    dispatch_tx: &mpsc::Sender<Vec<u8>>,
) -> Result<(), (NetworkDisconnectReason, String)> {
    let mut buffer = [0u8; 64 * 1024];
    loop {
        if let Some(tls) = tls.as_mut() {
            match tls.read_tls(socket) {
                Ok(0) => {
                    return Err((
                        NetworkDisconnectReason::PeerClosed,
                        "peer closed TLS connection".to_owned(),
                    ));
                }
                Ok(read) => {
                    let mut metrics = connection.metrics.lock().unwrap_or_else(|e| e.into_inner());
                    connection
                        .bytes_read
                        .fetch_add(read as u64, Ordering::Relaxed);
                    metrics.last_read_progress = Some(Instant::now());
                    drop(metrics);
                    if let Err(error) = tls.process_new_packets() {
                        return Err((
                            NetworkDisconnectReason::Protocol,
                            format!("TLS process failed: {error}"),
                        ));
                    }
                    loop {
                        match tls.reader().read(&mut buffer) {
                            Ok(0) => break,
                            Ok(read) => {
                                forward_read(connection, decoder, dispatch_tx, &buffer[..read])?
                            }
                            Err(error) if error.kind() == io::ErrorKind::WouldBlock => break,
                            Err(error) => {
                                return Err((
                                    NetworkDisconnectReason::Transport,
                                    format!("TLS plaintext read failed: {error}"),
                                ));
                            }
                        }
                    }
                }
                Err(error) if error.kind() == io::ErrorKind::WouldBlock => break,
                Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
                Err(error) => {
                    return Err((
                        NetworkDisconnectReason::Transport,
                        format!("TLS socket read failed: {error}"),
                    ));
                }
            }
        } else {
            match socket.read(&mut buffer) {
                Ok(0) => {
                    return Err((
                        NetworkDisconnectReason::PeerClosed,
                        "peer closed connection".to_owned(),
                    ));
                }
                Ok(read) => {
                    let mut metrics = connection.metrics.lock().unwrap_or_else(|e| e.into_inner());
                    connection
                        .bytes_read
                        .fetch_add(read as u64, Ordering::Relaxed);
                    metrics.last_read_progress = Some(Instant::now());
                    drop(metrics);
                    forward_read(connection, decoder, dispatch_tx, &buffer[..read])?;
                }
                Err(error) if error.kind() == io::ErrorKind::WouldBlock => break,
                Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
                Err(error) => {
                    return Err((
                        NetworkDisconnectReason::Transport,
                        format!("socket read failed: {error}"),
                    ));
                }
            }
        }
    }
    Ok(())
}

fn forward_read(
    connection: &Arc<Connection>,
    decoder: &mut FrameDecoder,
    dispatch_tx: &mpsc::Sender<Vec<u8>>,
    bytes: &[u8],
) -> Result<(), (NetworkDisconnectReason, String)> {
    let frames = decoder
        .push(bytes)
        .map_err(|error| (NetworkDisconnectReason::Protocol, error.to_string()))?;
    {
        let mut metrics = connection.metrics.lock().unwrap_or_else(|e| e.into_inner());
        metrics.decoder_buffered_bytes = decoder.buffered_bytes() as u64;
    }
    for frame in frames {
        connection.inbound_pending.fetch_add(1, Ordering::AcqRel);
        if dispatch_tx.send(frame).is_err() {
            return Err((
                NetworkDisconnectReason::Transport,
                "dispatch worker stopped".to_owned(),
            ));
        }
    }
    Ok(())
}

fn pump_write(
    connection: &Arc<Connection>,
    socket: &mut MioTcpStream,
    tls: &mut Option<ClientConnection>,
    current: &mut Option<CurrentFrame>,
) -> Result<(), (NetworkDisconnectReason, String)> {
    let Some(frame) = current.as_mut() else {
        if let Some(tls) = tls.as_mut() {
            drain_tls_output(connection, socket, tls)?;
        }
        return Ok(());
    };
    if let Some(tls) = tls.as_mut() {
        while frame.sent < frame.frame.len() {
            match tls.writer().write(&frame.frame[frame.sent..]) {
                Ok(0) => break,
                Ok(written) => {
                    frame.sent += written;
                    let mut metrics = connection.metrics.lock().unwrap_or_else(|e| e.into_inner());
                    metrics.current_frame_sent = frame.sent as u64;
                    metrics.last_write_progress = Some(Instant::now());
                    drop(metrics);
                    drain_tls_output(connection, socket, tls)?;
                }
                Err(error) if error.kind() == io::ErrorKind::WouldBlock => break,
                Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
                Err(error) => {
                    return Err((
                        NetworkDisconnectReason::Transport,
                        format!("TLS plaintext write failed: {error}"),
                    ));
                }
            }
        }
        drain_tls_output(connection, socket, tls)?;
        if frame.sent >= frame.frame.len() && !tls.wants_write() {
            complete_frame(connection, current);
        } else {
            let mut metrics = connection.metrics.lock().unwrap_or_else(|e| e.into_inner());
            metrics.tls_output_pending = tls.wants_write();
        }
    } else {
        while frame.sent < frame.frame.len() {
            match socket.write(&frame.frame[frame.sent..]) {
                Ok(0) => {
                    return Err((
                        NetworkDisconnectReason::Transport,
                        "socket write returned zero".to_owned(),
                    ));
                }
                Ok(written) => {
                    frame.sent += written;
                    let mut metrics = connection.metrics.lock().unwrap_or_else(|e| e.into_inner());
                    metrics.current_frame_sent = frame.sent as u64;
                    metrics.last_write_progress = Some(Instant::now());
                    connection
                        .bytes_written
                        .fetch_add(written as u64, Ordering::Relaxed);
                }
                Err(error) if error.kind() == io::ErrorKind::WouldBlock => break,
                Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
                Err(error) => {
                    return Err((
                        NetworkDisconnectReason::Transport,
                        format!("socket write failed: {error}"),
                    ));
                }
            }
        }
        if frame.sent >= frame.frame.len() {
            complete_frame(connection, current);
        }
    }
    Ok(())
}

fn drain_tls_output(
    connection: &Arc<Connection>,
    socket: &mut MioTcpStream,
    tls: &mut ClientConnection,
) -> Result<(), (NetworkDisconnectReason, String)> {
    loop {
        if !tls.wants_write() {
            let mut metrics = connection.metrics.lock().unwrap_or_else(|e| e.into_inner());
            metrics.tls_output_pending = false;
            return Ok(());
        }
        match tls.write_tls(socket) {
            Ok(0) => return Ok(()),
            Ok(written) => {
                let mut metrics = connection.metrics.lock().unwrap_or_else(|e| e.into_inner());
                connection
                    .bytes_written
                    .fetch_add(written as u64, Ordering::Relaxed);
                metrics.tls_output_pending = true;
                metrics.last_write_progress = Some(Instant::now());
            }
            Err(error) if error.kind() == io::ErrorKind::WouldBlock => return Ok(()),
            Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
            Err(error) => {
                return Err((
                    NetworkDisconnectReason::Transport,
                    format!("TLS socket write failed: {error}"),
                ));
            }
        }
    }
}

fn complete_frame(connection: &Arc<Connection>, current: &mut Option<CurrentFrame>) {
    if let Some(frame) = current.take() {
        if let Some(completion) = frame.completion {
            let _ = completion.try_send(());
        }
        let mut metrics = connection.metrics.lock().unwrap_or_else(|e| e.into_inner());
        metrics.current_frame_priority = 0;
        metrics.current_frame_length = 0;
        metrics.current_frame_sent = frame.frame.len() as u64;
        metrics.current_frame_started = None;
        metrics.tls_output_pending = false;
    }
}
