use std::env;
use std::process::ExitCode;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::thread;
use std::time::Duration;
use std::time::Instant;

use network_core::client::ConnectionAuthenticator;
use network_core::client::DiskSession;
use network_core::client::GatewayConnection;
use network_core::client::SessionDescriber;
use network_core::client::SessionOpener;
use network_core::transport::TransportEndpoint;

#[derive(Debug, Clone)]
struct Config {
    addr: String,
    claim_code: String,
    duration_secs: u64,
    read_workers: usize,
    write_workers: usize,
    describe_interval_ms: u64,
    chunk_bytes: usize,
}

#[derive(Default)]
struct Stats {
    read_ops: AtomicU64,
    write_ops: AtomicU64,
    describe_ops: AtomicU64,
    errors: AtomicU64,
}

fn main() -> ExitCode {
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(message) => {
            eprintln!("{message}");
            ExitCode::from(1)
        }
    }
}

fn run() -> Result<(), String> {
    let config = Config::from_args(env::args().skip(1).collect())?;
    println!(
        "client-stress addr={} duration_secs={} read_workers={} write_workers={} chunk_bytes={}",
        config.addr,
        config.duration_secs,
        config.read_workers,
        config.write_workers,
        config.chunk_bytes
    );

    let connection = GatewayConnection::new(TransportEndpoint::new(config.addr.clone()));
    connection.set_disconnect_handler(Some(Arc::new(|| {
        eprintln!("client-stress disconnect handler fired");
    })));
    connection.set_session_notice_handler(Some(Arc::new(|notice| {
        eprintln!(
            "client-stress session close notice session_id={} reason={}",
            notice.session_id, notice.reason_code
        );
    })));
    connection
        .connect()
        .map_err(|error| format!("connect failed: {error}"))?;

    let session_id = open_with_retry(connection.clone(), &config.claim_code)?;
    let describer = SessionDescriber::new(connection.clone());
    let metadata = describer
        .describe(session_id)
        .map_err(|error| format!("describe failed: {error}"))?;
    if metadata.disk_size_bytes == 0 {
        return Err("describe returned zero disk size".to_string());
    }

    let session = DiskSession::new(
        connection.clone(),
        session_id,
        network_core::config::NetworkRuntimeConfigHandle::default(),
    )
    .map_err(|error| format!("session create failed: {error}"))?;
    let session = Arc::new(session);

    let stats = Arc::new(Stats::default());
    let stop = Arc::new(AtomicBool::new(false));
    let first_error = Arc::new(Mutex::new(None::<String>));
    let deadline = Instant::now() + Duration::from_secs(config.duration_secs);
    let max_offset = metadata
        .disk_size_bytes
        .saturating_sub(config.chunk_bytes as u64)
        .max(1);

    let mut workers = Vec::new();
    for worker_id in 0..config.read_workers {
        workers.push(spawn_read_worker(
            worker_id,
            session.clone(),
            config.chunk_bytes,
            max_offset,
            deadline,
            stop.clone(),
            stats.clone(),
            first_error.clone(),
        ));
    }
    for worker_id in 0..config.write_workers {
        workers.push(spawn_write_worker(
            worker_id,
            session.clone(),
            config.chunk_bytes,
            max_offset,
            deadline,
            stop.clone(),
            stats.clone(),
            first_error.clone(),
        ));
    }
    workers.push(spawn_describe_worker(
        session_id,
        describer,
        config.describe_interval_ms,
        deadline,
        stop.clone(),
        stats.clone(),
        first_error.clone(),
    ));

    for worker in workers {
        let _ = worker.join();
    }
    stop.store(true, Ordering::Release);

    let _ = session.close();
    let _ = connection.close();

    println!(
        "client-stress summary read_ops={} write_ops={} describe_ops={} errors={}",
        stats.read_ops.load(Ordering::Relaxed),
        stats.write_ops.load(Ordering::Relaxed),
        stats.describe_ops.load(Ordering::Relaxed),
        stats.errors.load(Ordering::Relaxed),
    );

    if let Some(error) = first_error.lock().expect("first_error mutex poisoned").clone() {
        return Err(error);
    }
    Ok(())
}

#[allow(unused_assignments)]
fn open_with_retry(connection: Arc<GatewayConnection>, claim_code: &str) -> Result<u64, String> {
    let authenticator = ConnectionAuthenticator::new(connection.clone());
    let opener = SessionOpener::new(connection);
    let deadline = Instant::now() + Duration::from_secs(5);
    let mut last_error = None::<String>;

    loop {
        let grant = match authenticator.authenticate(claim_code) {
            Ok(grant) => grant,
            Err(error) => {
                last_error = Some(format!("authenticate failed: {error}"));
                if Instant::now() >= deadline {
                    return Err(last_error.unwrap_or_else(|| "authenticate failed".to_string()));
                }
                thread::sleep(Duration::from_millis(200));
                continue;
            }
        };

        match opener.open(&grant) {
            Ok(session_id) => return Ok(session_id),
            Err(error) => {
                last_error = Some(format!("open failed: {error}"));
                if Instant::now() >= deadline {
                    return Err(last_error.unwrap_or_else(|| "open failed".to_string()));
                }
                thread::sleep(Duration::from_millis(200));
            }
        }
    }
}

fn spawn_read_worker(
    worker_id: usize,
    session: Arc<DiskSession>,
    chunk_bytes: usize,
    max_offset: u64,
    deadline: Instant,
    stop: Arc<AtomicBool>,
    stats: Arc<Stats>,
    first_error: Arc<Mutex<Option<String>>>,
) -> thread::JoinHandle<()> {
    thread::spawn(move || {
        let mut state = seed_for_worker(worker_id as u64 + 1);
        let mut buffer = vec![0u8; chunk_bytes];
        while !stop.load(Ordering::Acquire) && Instant::now() < deadline {
            let offset = next_offset(&mut state, max_offset);
            if let Err(error) = session.read_at(offset, &mut buffer) {
                record_error(
                    &stop,
                    &stats,
                    &first_error,
                    format!("read worker {worker_id} failed at offset {offset}: {error}"),
                );
                return;
            }
            stats.read_ops.fetch_add(1, Ordering::Relaxed);
        }
    })
}

fn spawn_write_worker(
    worker_id: usize,
    session: Arc<DiskSession>,
    chunk_bytes: usize,
    max_offset: u64,
    deadline: Instant,
    stop: Arc<AtomicBool>,
    stats: Arc<Stats>,
    first_error: Arc<Mutex<Option<String>>>,
) -> thread::JoinHandle<()> {
    thread::spawn(move || {
        let mut state = seed_for_worker(0x1000 + worker_id as u64);
        let mut iteration = 0u64;
        while !stop.load(Ordering::Acquire) && Instant::now() < deadline {
            let offset = next_offset(&mut state, max_offset);
            let payload = pattern_for_write(worker_id, iteration, chunk_bytes);
            if let Err(error) = session.write_at(offset, &payload) {
                record_error(
                    &stop,
                    &stats,
                    &first_error,
                    format!("write worker {worker_id} failed at offset {offset}: {error}"),
                );
                return;
            }
            iteration = iteration.wrapping_add(1);
            stats.write_ops.fetch_add(1, Ordering::Relaxed);
        }
    })
}

fn spawn_describe_worker(
    session_id: u64,
    describer: SessionDescriber,
    interval_ms: u64,
    deadline: Instant,
    stop: Arc<AtomicBool>,
    stats: Arc<Stats>,
    first_error: Arc<Mutex<Option<String>>>,
) -> thread::JoinHandle<()> {
    thread::spawn(move || {
        let sleep_duration = Duration::from_millis(interval_ms.max(1));
        while !stop.load(Ordering::Acquire) && Instant::now() < deadline {
            thread::sleep(sleep_duration);
            if stop.load(Ordering::Acquire) || Instant::now() >= deadline {
                break;
            }
            if let Err(error) = describer.describe(session_id) {
                record_error(
                    &stop,
                    &stats,
                    &first_error,
                    format!("describe worker failed: {error}"),
                );
                return;
            }
            stats.describe_ops.fetch_add(1, Ordering::Relaxed);
        }
    })
}

fn record_error(
    stop: &AtomicBool,
    stats: &Stats,
    first_error: &Mutex<Option<String>>,
    message: String,
) {
    stats.errors.fetch_add(1, Ordering::Relaxed);
    stop.store(true, Ordering::Release);
    let mut first = first_error.lock().expect("first_error mutex poisoned");
    if first.is_none() {
        *first = Some(message);
    }
}

fn pattern_for_write(worker_id: usize, iteration: u64, chunk_bytes: usize) -> Vec<u8> {
    let mut state = seed_for_worker(((worker_id as u64) << 32) ^ iteration ^ 0xA24BAED4);
    let mut output = Vec::with_capacity(chunk_bytes);
    for _ in 0..chunk_bytes {
        state ^= state << 7;
        state ^= state >> 9;
        state = state.wrapping_mul(0x9E3779B97F4A7C15);
        output.push((state & 0xFF) as u8);
    }
    output
}

fn seed_for_worker(seed: u64) -> u64 {
    let seeded = seed ^ 0x517CC1B727220A95;
    if seeded == 0 { 1 } else { seeded }
}

fn next_offset(state: &mut u64, max_offset: u64) -> u64 {
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    if max_offset == 0 { 0 } else { *state % max_offset }
}

impl Config {
    fn from_args(args: Vec<String>) -> Result<Self, String> {
        let mut addr = None;
        let mut claim_code = None;
        let mut duration_secs = 20u64;
        let mut read_workers = 8usize;
        let mut write_workers = 8usize;
        let mut describe_interval_ms = 1500u64;
        let mut chunk_bytes = 60 * 1024usize;

        let mut index = 0usize;
        while index < args.len() {
            let key = &args[index];
            index += 1;
            let value = if let Some((_, value)) = key.split_once('=') {
                value.to_string()
            } else {
                if index >= args.len() {
                    return Err(format!("missing value for argument {key}"));
                }
                let value = args[index].clone();
                index += 1;
                value
            };

            let normalized = key.split('=').next().unwrap_or(key.as_str());
            match normalized {
                "--addr" => addr = Some(value),
                "--claim-code" => claim_code = Some(value),
                "--duration-secs" => {
                    duration_secs = value
                        .parse()
                        .map_err(|_| format!("invalid duration-secs: {value}"))?;
                }
                "--read-workers" => {
                    read_workers = value
                        .parse()
                        .map_err(|_| format!("invalid read-workers: {value}"))?;
                }
                "--write-workers" => {
                    write_workers = value
                        .parse()
                        .map_err(|_| format!("invalid write-workers: {value}"))?;
                }
                "--describe-interval-ms" => {
                    describe_interval_ms = value
                        .parse()
                        .map_err(|_| format!("invalid describe-interval-ms: {value}"))?;
                }
                "--chunk-bytes" => {
                    chunk_bytes = value
                        .parse()
                        .map_err(|_| format!("invalid chunk-bytes: {value}"))?;
                }
                other => return Err(format!("unsupported argument: {other}")),
            }
        }

        let addr = addr.ok_or_else(|| "--addr is required".to_string())?;
        let claim_code = claim_code.ok_or_else(|| "--claim-code is required".to_string())?;
        if chunk_bytes == 0 {
            return Err("--chunk-bytes must be > 0".to_string());
        }
        if read_workers == 0 && write_workers == 0 {
            return Err("at least one read or write worker is required".to_string());
        }

        Ok(Self {
            addr,
            claim_code,
            duration_secs,
            read_workers,
            write_workers,
            describe_interval_ms,
            chunk_bytes,
        })
    }
}
