//! End-to-end data-plane probe: opens one session against a live storer and
//! measures how aggregate throughput scales with the number of concurrent
//! callers (offered queue depth).
//!
//! Usage:
//!   cargo run --release --example io_probe -p network_core -- \
//!     zydn://192.168.86.133:9736 <claim_code> read 1 4k 8

use std::sync::Arc;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::time::Duration;
use std::time::Instant;

use network_core::client::AuthCredentials;
use network_core::client::ConnectionAuthenticator;
use network_core::client::DiskSession;
use network_core::client::GatewayConnection;
use network_core::client::SessionOpener;
use network_core::config::NetworkRuntimeConfigHandle;
use network_core::config::ServerUrl;
use network_core::protocol::MAX_DATA_PLANE_RAW_BYTES;

fn main() {
    let mut args = std::env::args().skip(1);
    let url = args.next().expect("server url");
    let claim_code = args.next().expect("claim code");
    let mode = args.next().unwrap_or_else(|| "read".to_string());
    let depth: usize = args
        .next()
        .unwrap_or_else(|| "1".to_string())
        .parse()
        .expect("depth");
    let block: usize = match args.next().as_deref() {
        Some("1m") => 1024 * 1024,
        Some("64k") => MAX_DATA_PLANE_RAW_BYTES as usize,
        _ => 4096,
    };
    let seconds: f64 = args
        .next()
        .unwrap_or_else(|| "5".to_string())
        .parse()
        .expect("seconds");

    let server_url = ServerUrl::parse(&url).expect("server url parse");
    let connection = GatewayConnection::new(server_url);
    connection.connect().expect("connect");

    let credentials = AuthCredentials::from_claim_code(&claim_code).expect("claim code");
    let authenticator = ConnectionAuthenticator::new(Arc::clone(&connection));
    let grant = authenticator
        .authenticate_with_credentials(&credentials)
        .expect("authenticate");
    let opener = SessionOpener::new(Arc::clone(&connection));
    let info = opener
        .open(&grant, &[network_core::client::VERSION_RAW])
        .expect("open session");
    let session = DiskSession::new(
        Arc::clone(&connection),
        info.session_id,
        NetworkRuntimeConfigHandle::default(),
    )
    .expect("disk session");

    let stop = Arc::new(AtomicBool::new(false));
    let ops = Arc::new(AtomicU64::new(0));
    let latency_micros = Arc::new(AtomicU64::new(0));

    let mut handles = Vec::new();
    for worker in 0..depth {
        let session = session.clone();
        let stop = Arc::clone(&stop);
        let ops = Arc::clone(&ops);
        let latency_micros = Arc::clone(&latency_micros);
        let write = mode == "write";
        handles.push(std::thread::spawn(move || {
            let mut buffer = vec![0u8; block];
            let mut offset = (worker as u64) * 1024 * 1024;
            let mut rng = worker as u64 * 6364136223846793005 + 1442695040888963407;
            while !stop.load(Ordering::Relaxed) {
                rng = rng
                    .wrapping_mul(6364136223846793005)
                    .wrapping_add(1442695040888963407);
                offset = (rng >> 16) % (1024 * 1024 * 1024 / block as u64) * block as u64;
                let started = Instant::now();
                let result = if write {
                    session.write_at(offset, &buffer)
                } else {
                    session.read_at(offset, &mut buffer)
                };
                if result.is_err() {
                    std::process::exit(2);
                }
                latency_micros.fetch_add(
                    u64::try_from(started.elapsed().as_micros()).unwrap_or(u64::MAX),
                    Ordering::Relaxed,
                );
                ops.fetch_add(1, Ordering::Relaxed);
            }
        }));
    }

    std::thread::sleep(Duration::from_secs_f64(seconds));
    stop.store(true, Ordering::Relaxed);
    for handle in handles {
        let _ = handle.join();
    }

    let total = ops.load(Ordering::Relaxed);
    let iops = total as f64 / seconds;
    let avg_us = latency_micros.load(Ordering::Relaxed) as f64 / total.max(1) as f64;
    println!("{mode} depth={depth} block={block} ops={total} iops={iops:.1} avg_us={avg_us:.1}");
}
