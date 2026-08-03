use std::env;
use std::io::{self, Read, Write};
use std::net::{Shutdown, TcpListener, TcpStream};
use std::thread;
use std::time::{Duration, Instant};

use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::TcpStream as TokioTcpStream;

const DEFAULT_DELAY_MS: u64 = 100;
const DEFAULT_TIMEOUT_MS: u64 = 20;
const DEFAULT_PAYLOAD_BYTES: usize = 4 * 1024 * 1024;
const DEFAULT_FRAMES: usize = 4;
const DEFAULT_PEER_RECEIVE_BUFFER_BYTES: usize = 4096;
const DEFAULT_LOCAL_SEND_BUFFER_BYTES: usize = 0;
const TEST_DEADLINE: Duration = Duration::from_secs(3);

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Mode {
    SyncBlocking,
    SyncTimeout,
    SyncNonblocking,
    Tokio,
    WindowsOverlapped,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum PendingPolicy {
    Complete,
    Fatal,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Direction {
    Read,
    Write,
}

#[derive(Clone, Debug)]
struct Config {
    mode: Mode,
    direction: Direction,
    scenario: String,
    delay: Duration,
    timeout: Duration,
    payload_bytes: usize,
    frames: usize,
    peer_receive_buffer_bytes: usize,
    local_send_buffer_bytes: usize,
    peer_accept_delay: Duration,
    pending_policy: PendingPolicy,
}

fn main() {
    let config = match parse_config() {
        Ok(config) => config,
        Err(error) => {
            eprintln!("error={error}");
            print_usage();
            std::process::exit(2);
        }
    };

    println!(
        "event=run_start pid={} mode={:?} direction={:?} scenario={} pending_policy={:?} delay_ms={} timeout_ms={} payload_bytes={} frames={} peer_recv_buffer_bytes={} local_send_buffer_bytes={} peer_accept_delay_ms={}",
        std::process::id(),
        config.mode,
        config.direction,
        config.scenario,
        config.pending_policy,
        config.delay.as_millis(),
        config.timeout.as_millis(),
        config.payload_bytes,
        config.frames,
        config.peer_receive_buffer_bytes,
        config.local_send_buffer_bytes,
        config.peer_accept_delay.as_millis(),
    );

    match config.mode {
        Mode::Tokio => {
            let runtime = tokio::runtime::Builder::new_current_thread()
                .enable_io()
                .enable_time()
                .build()
                .expect("create tokio runtime");
            runtime.block_on(run_tokio(config));
        }
        Mode::WindowsOverlapped => {
            #[cfg(windows)]
            windows_overlapped::run(config);
            #[cfg(not(windows))]
            {
                eprintln!("error=windows-overlapped-is-windows-only");
                std::process::exit(2);
            }
        }
        Mode::SyncBlocking | Mode::SyncTimeout | Mode::SyncNonblocking => run_sync(config),
    }
}

fn run_sync(config: Config) {
    if config.mode == Mode::SyncBlocking && config.scenario == "idle" {
        eprintln!("error=sync-blocking-idle-would-block-forever");
        std::process::exit(2);
    }

    let listener = TcpListener::bind("127.0.0.1:0").expect("bind loopback listener");
    let address = listener.local_addr().expect("query listener address");
    let peer_config = config.clone();
    let peer = thread::spawn(move || run_sync_peer(listener, peer_config));

    let mut stream = TcpStream::connect(address).expect("connect loopback peer");
    stream.set_nodelay(true).expect("set TCP_NODELAY");
    if config.mode == Mode::SyncTimeout {
        stream
            .set_read_timeout(Some(config.timeout))
            .expect("set read timeout");
        stream
            .set_write_timeout(Some(config.timeout))
            .expect("set write timeout");
    }
    if config.mode == Mode::SyncNonblocking {
        stream.set_nonblocking(true).expect("set nonblocking");
    }
    if config.direction == Direction::Write && config.local_send_buffer_bytes > 0 {
        let socket = socket2::Socket::from(stream);
        socket
            .set_send_buffer_size(config.local_send_buffer_bytes)
            .expect("set local send buffer");
        stream = socket.into();
        println!(
            "event=local_socket_config send_buffer_bytes={}",
            config.local_send_buffer_bytes
        );
    }

    match config.direction {
        Direction::Read => run_sync_read(&mut stream, &config),
        Direction::Write => run_sync_write(&mut stream, &config),
    }

    let _ = stream.shutdown(Shutdown::Both);
    peer.join().expect("join sync peer");
    println!("event=run_end mode={:?}", config.mode);
}

fn run_sync_peer(listener: TcpListener, config: Config) {
    if !config.peer_accept_delay.is_zero() {
        println!(
            "event=peer_accept_delay delay_ms={}",
            config.peer_accept_delay.as_millis()
        );
        thread::sleep(config.peer_accept_delay);
    }
    let (mut stream, peer_address) = listener.accept().expect("accept loopback client");
    println!("event=peer_connected address={peer_address}");

    if config.direction == Direction::Write {
        let socket = socket2::Socket::from(stream);
        socket
            .set_recv_buffer_size(config.peer_receive_buffer_bytes)
            .expect("set peer receive buffer");
        stream = socket.into();
        println!(
            "event=peer_socket_config recv_buffer_bytes={}",
            config.peer_receive_buffer_bytes
        );
    }

    match config.direction {
        Direction::Read => {
            thread::sleep(config.delay);
            if config.scenario == "idle" {
                println!("event=peer_idle");
                thread::sleep(config.timeout + Duration::from_millis(50));
                return;
            }

            let payload = test_payload(config.payload_bytes);
            match config.scenario.as_str() {
                "fragmented" => {
                    let split = payload.len().max(2) / 2;
                    stream
                        .write_all(&payload[..split])
                        .expect("write first fragment");
                    println!("event=peer_write_fragment bytes={split}");
                    thread::sleep(config.delay);
                    stream
                        .write_all(&payload[split..])
                        .expect("write second fragment");
                    println!("event=peer_write_fragment bytes={}", payload.len() - split);
                }
                "burst" => {
                    for index in 0..config.frames {
                        stream.write_all(&payload).expect("write burst frame");
                        println!(
                            "event=peer_write_frame index={index} bytes={}",
                            payload.len()
                        );
                    }
                }
                _ => {
                    stream.write_all(&payload).expect("write payload");
                    println!("event=peer_write bytes={}", payload.len());
                }
            }
        }
        Direction::Write => {
            thread::sleep(config.delay);
            let _ = stream.set_read_timeout(Some(TEST_DEADLINE));
            let mut buffer = [0u8; 8192];
            let mut total = 0usize;
            loop {
                match stream.read(&mut buffer) {
                    Ok(0) => break,
                    Ok(read) => total += read,
                    Err(error) if error.kind() == io::ErrorKind::TimedOut => break,
                    Err(error) => {
                        println!(
                            "event=peer_read_error kind={:?} raw={:?}",
                            error.kind(),
                            error.raw_os_error()
                        );
                        break;
                    }
                }
            }
            println!("event=peer_read_complete bytes={total}");
        }
    }
}

fn run_sync_read(stream: &mut TcpStream, config: &Config) {
    let expected = if config.scenario == "burst" {
        config.payload_bytes * config.frames
    } else if config.scenario == "idle" {
        0
    } else {
        config.payload_bytes
    };
    let deadline = Instant::now() + TEST_DEADLINE;
    let mut total = 0usize;
    let mut attempts = 0usize;

    while Instant::now() < deadline {
        let mut buffer = [0u8; 8192];
        let started = Instant::now();
        match stream.read(&mut buffer) {
            Ok(0) => {
                println!(
                    "event=read_result op=sync_read result=eof bytes=0 elapsed_ms={}",
                    started.elapsed().as_micros() as f64 / 1000.0
                );
                break;
            }
            Ok(read) => {
                total += read;
                println!("event=read_result op=sync_read result=ok bytes={read} total={total} elapsed_ms={}", started.elapsed().as_micros() as f64 / 1000.0);
                if expected != 0 && total >= expected {
                    break;
                }
            }
            Err(error) => {
                attempts += 1;
                println!(
                    "event=read_result op=sync_read result=error kind={:?} raw={:?} retryable={} attempt={} elapsed_ms={}",
                    error.kind(),
                    error.raw_os_error(),
                    is_retryable_read_error(&error),
                    attempts,
                    started.elapsed().as_micros() as f64 / 1000.0,
                );
                if config.mode == Mode::SyncBlocking || !is_retryable_read_error(&error) {
                    break;
                }
                thread::sleep(Duration::from_millis(2));
            }
        }
    }

    println!(
        "event=read_complete op=sync_read bytes={total} expected={expected} attempts={attempts}"
    );
}

fn run_sync_write(stream: &mut TcpStream, config: &Config) {
    let payload = test_payload(config.payload_bytes);
    let started_at = Instant::now();
    let deadline = Instant::now() + TEST_DEADLINE;
    let mut offset = 0usize;
    let mut attempts = 0usize;

    while offset < payload.len() && Instant::now() < deadline {
        let started = Instant::now();
        match stream.write(&payload[offset..]) {
            Ok(0) => {
                println!("event=write_result op=sync_write result=write_zero offset={offset}");
                break;
            }
            Ok(written) => {
                offset += written;
                println!("event=write_result op=sync_write result=ok bytes={written} offset={offset} elapsed_ms={}", started.elapsed().as_micros() as f64 / 1000.0);
            }
            Err(error) => {
                attempts += 1;
                println!(
                    "event=write_result op=sync_write result=error kind={:?} raw={:?} retryable={} attempt={} offset={} elapsed_ms={}",
                    error.kind(),
                    error.raw_os_error(),
                    is_retryable_write_error(&error),
                    attempts,
                    offset,
                    started.elapsed().as_micros() as f64 / 1000.0,
                );
                if config.mode == Mode::SyncBlocking || !is_retryable_write_error(&error) {
                    break;
                }
                thread::sleep(Duration::from_millis(2));
            }
        }
    }

    let _ = stream.shutdown(Shutdown::Write);
    let result = if offset == payload.len() {
        "complete"
    } else if Instant::now() >= deadline {
        "deadline"
    } else {
        "stopped"
    };
    println!(
        "event=write_complete op=sync_write result={result} bytes={} expected={} attempts={attempts} elapsed_ms={}",
        offset,
        payload.len(),
        started_at.elapsed().as_micros() as f64 / 1000.0
    );
}

async fn run_tokio(config: Config) {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind loopback listener");
    let address = listener.local_addr().expect("query listener address");
    let peer_config = config.clone();
    let peer = thread::spawn(move || run_sync_peer(listener, peer_config));

    let mut stream = TokioTcpStream::connect(address)
        .await
        .expect("connect loopback peer");
    stream.set_nodelay(true).expect("set TCP_NODELAY");
    if config.direction == Direction::Write && config.local_send_buffer_bytes > 0 {
        let std_stream = stream.into_std().expect("convert Tokio stream");
        let socket = socket2::Socket::from(std_stream);
        socket
            .set_send_buffer_size(config.local_send_buffer_bytes)
            .expect("set local send buffer");
        stream = TokioTcpStream::from_std(socket.into()).expect("convert configured stream");
        println!(
            "event=local_socket_config send_buffer_bytes={}",
            config.local_send_buffer_bytes
        );
    }

    match config.direction {
        Direction::Read => run_tokio_read(&mut stream, &config).await,
        Direction::Write => run_tokio_write(&mut stream, &config).await,
    }

    let _ = stream.shutdown().await;
    peer.join().expect("join tokio peer");
    println!("event=run_end mode=Tokio");
}

async fn run_tokio_read(stream: &mut TokioTcpStream, config: &Config) {
    let expected = if config.scenario == "burst" {
        config.payload_bytes * config.frames
    } else if config.scenario == "idle" {
        0
    } else {
        config.payload_bytes
    };
    let mut total = 0usize;
    let mut buffer = [0u8; 8192];

    match stream.try_read(&mut buffer) {
        Ok(read) => {
            total += read;
            println!("event=read_result op=tokio_try_read result=ok bytes={read} total={total}");
        }
        Err(error) => println!(
            "event=read_result op=tokio_try_read result=error kind={:?} raw={:?} retryable={}",
            error.kind(),
            error.raw_os_error(),
            is_retryable_read_error(&error),
        ),
    }

    let deadline = Instant::now() + TEST_DEADLINE;
    while Instant::now() < deadline && (expected == 0 || total < expected) {
        let started = Instant::now();
        let result = tokio::time::timeout(config.timeout, stream.read(&mut buffer)).await;
        match result {
            Ok(Ok(0)) => {
                println!("event=read_result op=tokio_read result=eof bytes=0");
                break;
            }
            Ok(Ok(read)) => {
                total += read;
                println!("event=read_result op=tokio_read result=ok bytes={read} total={total} elapsed_ms={}", started.elapsed().as_micros() as f64 / 1000.0);
            }
            Ok(Err(error)) => {
                println!("event=read_result op=tokio_read result=error kind={:?} raw={:?} retryable={} elapsed_ms={}", error.kind(), error.raw_os_error(), is_retryable_read_error(&error), started.elapsed().as_micros() as f64 / 1000.0);
                break;
            }
            Err(_) => {
                println!(
                    "event=read_result op=tokio_read result=harness_timeout elapsed_ms={}",
                    started.elapsed().as_micros() as f64 / 1000.0
                );
                if expected == 0 {
                    break;
                }
            }
        }
    }

    println!("event=read_complete op=tokio_read bytes={total} expected={expected}");
}

async fn run_tokio_write(stream: &mut TokioTcpStream, config: &Config) {
    let payload = test_payload(config.payload_bytes);
    let mut offset = 0usize;
    let started = Instant::now();
    let result = tokio::time::timeout(TEST_DEADLINE, async {
        while offset < payload.len() {
            match stream.write(&payload[offset..]).await {
                Ok(0) => return Err(io::Error::new(io::ErrorKind::WriteZero, "write zero")),
                Ok(written) => {
                    offset += written;
                    println!("event=write_result op=tokio_write result=ok bytes={written} offset={offset}");
                }
                Err(error) => {
                    println!("event=write_result op=tokio_write result=error kind={:?} raw={:?} retryable={}", error.kind(), error.raw_os_error(), is_retryable_write_error(&error));
                    return Err(error);
                }
            }
        }
        Ok::<(), io::Error>(())
    })
    .await;

    match result {
        Ok(Ok(())) => println!("event=write_complete op=tokio_write bytes={} expected={} elapsed_ms={}", offset, payload.len(), started.elapsed().as_micros() as f64 / 1000.0),
        Ok(Err(error)) => println!("event=write_complete op=tokio_write result=error bytes={} expected={} kind={:?} raw={:?}", offset, payload.len(), error.kind(), error.raw_os_error()),
        Err(_) => println!("event=write_complete op=tokio_write result=harness_timeout bytes={} expected={} elapsed_ms={}", offset, payload.len(), started.elapsed().as_micros() as f64 / 1000.0),
    }
}

fn test_payload(size: usize) -> Vec<u8> {
    (0..size)
        .map(|index| (index as u8).wrapping_mul(31))
        .collect()
}

fn is_retryable_read_error(error: &io::Error) -> bool {
    if matches!(
        error.kind(),
        io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut
    ) {
        return true;
    }
    is_windows_pending(error)
}

fn is_retryable_write_error(error: &io::Error) -> bool {
    if matches!(
        error.kind(),
        io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut
    ) {
        return true;
    }
    is_windows_pending(error)
}

fn is_windows_pending(error: &io::Error) -> bool {
    #[cfg(windows)]
    {
        return error.raw_os_error() == Some(997);
    }
    #[cfg(not(windows))]
    {
        let _ = error;
        false
    }
}

fn parse_config() -> Result<Config, String> {
    let args: Vec<String> = env::args().skip(1).collect();
    let mode = match value(&args, "--mode").as_deref().unwrap_or("sync-timeout") {
        "sync-blocking" => Mode::SyncBlocking,
        "sync-timeout" => Mode::SyncTimeout,
        "sync-nonblocking" => Mode::SyncNonblocking,
        "tokio" => Mode::Tokio,
        "windows-overlapped" => Mode::WindowsOverlapped,
        other => return Err(format!("unknown-mode={other}")),
    };
    let direction = match value(&args, "--direction").as_deref().unwrap_or("read") {
        "read" => Direction::Read,
        "write" => Direction::Write,
        other => return Err(format!("unknown-direction={other}")),
    };
    let scenario = value(&args, "--scenario").unwrap_or_else(|| "delayed".to_string());
    if !matches!(
        scenario.as_str(),
        "idle" | "delayed" | "fragmented" | "burst"
    ) {
        return Err(format!("unknown-scenario={scenario}"));
    }
    let pending_policy = match value(&args, "--pending-policy")
        .as_deref()
        .unwrap_or("complete")
    {
        "complete" => PendingPolicy::Complete,
        "fatal" => PendingPolicy::Fatal,
        other => return Err(format!("unknown-pending-policy={other}")),
    };

    Ok(Config {
        mode,
        direction,
        scenario,
        delay: Duration::from_millis(parse_u64(&args, "--delay-ms", DEFAULT_DELAY_MS)?),
        timeout: Duration::from_millis(parse_u64(&args, "--timeout-ms", DEFAULT_TIMEOUT_MS)?),
        payload_bytes: parse_usize(&args, "--payload-bytes", DEFAULT_PAYLOAD_BYTES)?,
        frames: parse_usize(&args, "--frames", DEFAULT_FRAMES)?,
        peer_receive_buffer_bytes: parse_usize(
            &args,
            "--peer-recv-buffer-bytes",
            DEFAULT_PEER_RECEIVE_BUFFER_BYTES,
        )?,
        local_send_buffer_bytes: parse_usize(
            &args,
            "--local-send-buffer-bytes",
            DEFAULT_LOCAL_SEND_BUFFER_BYTES,
        )?,
        peer_accept_delay: Duration::from_millis(parse_u64(&args, "--peer-accept-delay-ms", 0)?),
        pending_policy,
    })
}

fn value(args: &[String], name: &str) -> Option<String> {
    args.windows(2)
        .find(|pair| pair[0] == name)
        .map(|pair| pair[1].clone())
}

fn parse_u64(args: &[String], name: &str, default: u64) -> Result<u64, String> {
    value(args, name)
        .map(|value| value.parse().map_err(|_| format!("invalid-{name}={value}")))
        .unwrap_or(Ok(default))
}

fn parse_usize(args: &[String], name: &str, default: usize) -> Result<usize, String> {
    value(args, name)
        .map(|value| value.parse().map_err(|_| format!("invalid-{name}={value}")))
        .unwrap_or(Ok(default))
}

fn print_usage() {
    eprintln!("usage: io-pending-lab [--mode sync-blocking|sync-timeout|sync-nonblocking|tokio|windows-overlapped] [--direction read|write] [--scenario idle|delayed|fragmented|burst] [--pending-policy complete|fatal] [--delay-ms N] [--timeout-ms N] [--payload-bytes N] [--frames N] [--peer-recv-buffer-bytes N] [--local-send-buffer-bytes N] [--peer-accept-delay-ms N]");
}

#[cfg(windows)]
mod windows_overlapped {
    use super::{test_payload, Config, Direction, PendingPolicy, TEST_DEADLINE};
    use socket2::{Domain, Protocol, SockAddr, Socket, Type};
    use std::io::{self, Read, Write};
    use std::net::{Shutdown, TcpListener};
    use std::os::windows::io::AsRawSocket;
    use std::thread;
    use std::time::Instant;
    use windows_sys::Win32::Networking::WinSock::{
        WSAGetLastError, WSAGetOverlappedResult, WSARecv, WSASend, SOCKET, SOCKET_ERROR, WSABUF,
        WSA_IO_PENDING,
    };
    use windows_sys::Win32::System::IO::OVERLAPPED;

    pub(super) fn run(config: Config) {
        if config.scenario == "idle" {
            eprintln!("error=windows-overlapped-idle-is-not-supported");
            std::process::exit(2);
        }
        if config.payload_bytes == 0 || config.payload_bytes > u32::MAX as usize {
            eprintln!("error=payload-bytes-must-be-between-1-and-u32-max");
            std::process::exit(2);
        }

        let listener = TcpListener::bind("127.0.0.1:0").expect("bind loopback listener");
        let address = listener.local_addr().expect("query listener address");
        let peer_config = config.clone();
        let peer = thread::spawn(move || run_peer(listener, peer_config));

        let socket = Socket::new(Domain::IPV4, Type::STREAM, Some(Protocol::TCP))
            .expect("create overlapped socket");
        socket.set_tcp_nodelay(true).expect("set TCP_NODELAY");
        if config.direction == Direction::Write && config.local_send_buffer_bytes > 0 {
            socket
                .set_send_buffer_size(config.local_send_buffer_bytes)
                .expect("set local send buffer");
            println!(
                "event=local_socket_config send_buffer_bytes={}",
                config.local_send_buffer_bytes
            );
        }
        socket
            .connect(&SockAddr::from(address))
            .expect("connect loopback peer");
        let raw_socket = socket.as_raw_socket() as SOCKET;
        println!(
            "event=overlapped_socket_created raw_socket={} socket_model=WSA_FLAG_OVERLAPPED source=socket2-windows",
            raw_socket
        );

        let result = match config.direction {
            Direction::Read => run_read(raw_socket, &socket, &config),
            Direction::Write => run_write(raw_socket, &socket, &config),
        };

        let _ = socket.shutdown(Shutdown::Both);
        drop(socket);
        peer.join().expect("join overlapped peer");
        println!("event=run_end mode=WindowsOverlapped result={result}");
    }

    fn run_peer(listener: TcpListener, config: Config) {
        if !config.peer_accept_delay.is_zero() {
            println!(
                "event=peer_accept_delay delay_ms={}",
                config.peer_accept_delay.as_millis()
            );
            thread::sleep(config.peer_accept_delay);
        }
        let (mut stream, peer_address) = listener.accept().expect("accept loopback client");
        println!("event=peer_connected address={peer_address}");

        if config.direction == Direction::Write {
            let socket = Socket::from(stream);
            socket
                .set_recv_buffer_size(config.peer_receive_buffer_bytes)
                .expect("set peer receive buffer");
            stream = socket.into();
            println!(
                "event=peer_socket_config recv_buffer_bytes={}",
                config.peer_receive_buffer_bytes
            );
        }

        match config.direction {
            Direction::Read => {
                thread::sleep(config.delay);
                let payload = test_payload(config.payload_bytes);
                match stream.write_all(&payload) {
                    Ok(()) => println!("event=peer_write bytes={}", payload.len()),
                    Err(error) => println!(
                        "event=peer_write_error kind={:?} raw={:?}",
                        error.kind(),
                        error.raw_os_error()
                    ),
                }
            }
            Direction::Write => {
                thread::sleep(config.delay);
                let _ = stream.set_read_timeout(Some(TEST_DEADLINE));
                let mut buffer = [0u8; 8192];
                let mut total = 0usize;
                loop {
                    match stream.read(&mut buffer) {
                        Ok(0) => break,
                        Ok(read) => total += read,
                        Err(error) if error.kind() == io::ErrorKind::TimedOut => break,
                        Err(error) => {
                            println!(
                                "event=peer_read_error kind={:?} raw={:?}",
                                error.kind(),
                                error.raw_os_error()
                            );
                            break;
                        }
                    }
                }
                println!("event=peer_read_complete bytes={total}");
            }
        }
    }

    fn run_read(raw_socket: SOCKET, socket: &Socket, config: &Config) -> &'static str {
        let mut buffer = vec![0u8; config.payload_bytes];
        let mut overlapped = OVERLAPPED::default();
        let mut flags = 0u32;
        let mut immediate_bytes = 0u32;
        let wsabuf = WSABUF {
            len: buffer.len() as u32,
            buf: buffer.as_mut_ptr() as _,
        };
        let started = Instant::now();
        let return_value = unsafe {
            WSARecv(
                raw_socket,
                &wsabuf,
                1,
                &mut immediate_bytes,
                &mut flags,
                &mut overlapped,
                None,
            )
        };

        if return_value != SOCKET_ERROR {
            println!(
                "event=overlapped_result op=WSARecv result=immediate_complete raw=0 bytes={} expected={} elapsed_ms={}",
                immediate_bytes,
                buffer.len(),
                elapsed_ms(started)
            );
            return "complete";
        }

        let raw_error = unsafe { WSAGetLastError() };
        println!(
            "event=overlapped_submit op=WSARecv return=SOCKET_ERROR raw={} pending={} bytes_arg={} flags_arg={} elapsed_ms={}",
            raw_error,
            raw_error == WSA_IO_PENDING,
            immediate_bytes,
            flags,
            elapsed_ms(started)
        );
        if raw_error != WSA_IO_PENDING {
            return "fatal";
        }

        if config.pending_policy == PendingPolicy::Fatal {
            println!(
                "event=overlapped_pending_policy op=WSARecv pending_policy=fatal action=shutdown_tcp buffer_release=deferred"
            );
            let _ = socket.shutdown(Shutdown::Both);
            log_completion(raw_socket, &overlapped, started, "after_fatal_shutdown");
            return "fatal";
        }

        if log_completion(raw_socket, &overlapped, started, "complete").is_some() {
            "complete"
        } else {
            "fatal"
        }
    }

    fn run_write(raw_socket: SOCKET, socket: &Socket, config: &Config) -> &'static str {
        let payload = test_payload(config.payload_bytes);
        let mut offset = 0usize;
        let started = Instant::now();

        while offset < payload.len() {
            let remaining = payload.len() - offset;
            let mut overlapped = OVERLAPPED::default();
            let mut immediate_bytes = 0u32;
            let wsabuf = WSABUF {
                len: remaining as u32,
                buf: payload[offset..].as_ptr() as _,
            };
            let submit_started = Instant::now();
            let return_value = unsafe {
                WSASend(
                    raw_socket,
                    &wsabuf,
                    1,
                    &mut immediate_bytes,
                    0,
                    &mut overlapped,
                    None,
                )
            };

            if return_value != SOCKET_ERROR {
                offset += immediate_bytes as usize;
                println!(
                    "event=overlapped_result op=WSASend result=immediate_complete raw=0 bytes={} offset={} expected={} elapsed_ms={} submit_elapsed_ms={}",
                    immediate_bytes,
                    offset,
                    payload.len(),
                    elapsed_ms(started),
                    elapsed_ms(submit_started)
                );
                if immediate_bytes == 0 {
                    return "fatal";
                }
                continue;
            }

            let raw_error = unsafe { WSAGetLastError() };
            println!(
                "event=overlapped_submit op=WSASend return=SOCKET_ERROR raw={} pending={} bytes_arg={} offset={} expected={} elapsed_ms={} submit_elapsed_ms={}",
                raw_error,
                raw_error == WSA_IO_PENDING,
                immediate_bytes,
                offset,
                payload.len(),
                elapsed_ms(started),
                elapsed_ms(submit_started)
            );
            if raw_error != WSA_IO_PENDING {
                return "fatal";
            }

            if config.pending_policy == PendingPolicy::Fatal {
                println!(
                    "event=overlapped_pending_policy op=WSASend pending_policy=fatal action=shutdown_tcp buffer_release=deferred offset={}",
                    offset
                );
                let _ = socket.shutdown(Shutdown::Both);
                log_completion(raw_socket, &overlapped, started, "after_fatal_shutdown");
                return "fatal";
            }

            let completed = log_completion(raw_socket, &overlapped, started, "complete");
            if let Some(bytes) = completed {
                if bytes == 0 {
                    return "fatal";
                }
                offset += bytes as usize;
            } else {
                return "fatal";
            }
        }

        "complete"
    }

    fn log_completion(
        raw_socket: SOCKET,
        overlapped: &OVERLAPPED,
        started: Instant,
        phase: &str,
    ) -> Option<u32> {
        let mut transferred = 0u32;
        let mut flags = 0u32;
        let completed = unsafe {
            WSAGetOverlappedResult(raw_socket, overlapped, &mut transferred, 1, &mut flags)
        };
        if completed == 0 {
            let raw_error = unsafe { WSAGetLastError() };
            println!(
                "event=overlapped_completion result=error phase={} raw={} bytes={} flags={} elapsed_ms={}",
                phase,
                raw_error,
                transferred,
                flags,
                elapsed_ms(started)
            );
            None
        } else {
            println!(
                "event=overlapped_completion result=complete phase={} raw=0 bytes={} flags={} elapsed_ms={}",
                phase,
                transferred,
                flags,
                elapsed_ms(started)
            );
            Some(transferred)
        }
    }

    fn elapsed_ms(started: Instant) -> f64 {
        started.elapsed().as_micros() as f64 / 1000.0
    }
}
