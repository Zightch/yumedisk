#![cfg(windows)]
#![deny(unsafe_op_in_unsafe_fn)]

//! A reproducible disabled/enabled overhead probe for the YDDR host path.
//!
//! Run each mode in a fresh process so the process-global manager has the same lifetime shape as a
//! product host. Both modes load the same observer DLL and install the same manager; only enabled
//! mode starts a diagnostic session and activates the providers.

use std::env;
use std::error::Error;
use std::fs;
use std::fs::OpenOptions;
use std::io;
use std::io::Read;
use std::io::Write;
use std::net::TcpListener;
use std::net::TcpStream;
use std::sync::Arc;
use std::thread;
use std::time::Instant;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use windows_sys::Win32::Foundation::FILETIME;
use windows_sys::Win32::System::ProcessStatus::GetProcessMemoryInfo;
use windows_sys::Win32::System::ProcessStatus::PROCESS_MEMORY_COUNTERS;
use windows_sys::Win32::System::ProcessStatus::PROCESS_MEMORY_COUNTERS_EX;
use windows_sys::Win32::System::Threading::GetCurrentProcess;
use windows_sys::Win32::System::Threading::GetProcessTimes;
use yddr::DiagnosticManagerConfig;
use yddr::DiagnosticProvider;
use yddr::ProcessObserver;
use yddr::RecorderMetricsSnapshot;
use yddr::WinApiObserver;
use yddr::install_process_session_manager;

const DEFAULT_ITERATIONS: usize = 4096;
const BLOCK_BYTES: usize = 4096;

#[derive(Debug, Clone, Copy, Default)]
struct ProcessSample {
    user_100ns: u64,
    kernel_100ns: u64,
    working_set_bytes: u64,
    private_bytes: u64,
}

#[derive(Debug, Clone, Copy)]
struct WorkloadResult {
    elapsed_ms: f64,
    bytes: u64,
    network_latency: LatencySummary,
    file_write_latency: LatencySummary,
    file_read_latency: LatencySummary,
    file_sync_ms: f64,
}

#[derive(Debug, Clone, Copy, Default)]
struct LatencySummary {
    p50_us: f64,
    p95_us: f64,
    p99_us: f64,
    max_us: f64,
}

fn main() -> Result<(), Box<dyn Error>> {
    let mut arguments = env::args().skip(1);
    let mode = arguments
        .next()
        .ok_or("usage: overhead-probe <disabled|enabled> <yddr-winapi.dll> [iterations]")?;
    let enabled = match mode.as_str() {
        "disabled" => false,
        "enabled" => true,
        _ => return Err("mode must be disabled or enabled".into()),
    };
    let dll_path = arguments
        .next()
        .ok_or("usage: overhead-probe <disabled|enabled> <yddr-winapi.dll> [iterations]")?;
    let iterations = arguments
        .next()
        .map(|value| value.parse::<usize>())
        .transpose()?
        .unwrap_or(DEFAULT_ITERATIONS);
    if iterations == 0 {
        return Err("iterations must be greater than zero".into());
    }

    let initial = ProcessSample::capture()?;
    let log_root = unique_root("yddr-overhead-probe");
    let process = Arc::new(ProcessObserver::default()) as Arc<dyn DiagnosticProvider>;
    let observer = WinApiObserver::load(&dll_path)?;
    let native_provider = observer.clone() as Arc<dyn DiagnosticProvider>;
    let manager = install_process_session_manager(
        DiagnosticManagerConfig::new(&log_root, "yddr-overhead-probe"),
        vec![process, native_provider],
    )?;
    if enabled {
        manager.start()?;
    }

    let before = ProcessSample::capture()?;
    let workload = run_workload(iterations);
    let after = ProcessSample::capture();

    // Always attempt to stop and shut down the process-global manager before propagating a
    // workload or sampling failure. This mirrors the bounded product lifecycle even on failure.
    let status = if enabled {
        manager.stop()
    } else {
        Ok(manager.status())
    };
    let observer_status = observer.status();
    let shutdown = manager.shutdown();

    let workload = workload?;
    let after = after?;
    let status = status?;
    let observer_status = observer_status?;
    shutdown?;
    let recorder = status.recorder;
    let log_root_exists = log_root.exists();
    let session_directories = count_session_directories(&log_root)?;

    println!("mode={mode}");
    println!("iterations={iterations}");
    println!("bytes={}", workload.bytes);
    println!("elapsed_ms={:.3}", workload.elapsed_ms);
    println!(
        "throughput_mib_s={:.3}",
        workload.bytes as f64 / workload.elapsed_ms / 1_048.576
    );
    print_latency("network", workload.network_latency);
    print_latency("file_write", workload.file_write_latency);
    print_latency("file_read", workload.file_read_latency);
    println!("file_sync_ms={:.3}", workload.file_sync_ms);
    println!(
        "user_cpu_ms={:.3}",
        elapsed_cpu_millis(before.user_100ns, after.user_100ns)
    );
    println!(
        "kernel_cpu_ms={:.3}",
        elapsed_cpu_millis(before.kernel_100ns, after.kernel_100ns)
    );
    println!(
        "setup_working_set_delta={}",
        signed_delta(initial.working_set_bytes, before.working_set_bytes)
    );
    println!(
        "setup_private_bytes_delta={}",
        signed_delta(initial.private_bytes, before.private_bytes)
    );
    println!("working_set_before={}", before.working_set_bytes);
    println!("working_set_after={}", after.working_set_bytes);
    println!("private_bytes_before={}", before.private_bytes);
    println!("private_bytes_after={}", after.private_bytes);
    println!("manager_state={:?}", status.state);
    println!("recorder_present={}", recorder.is_some());
    println!("session_present={}", status.session.is_some());
    println!("log_root_exists={log_root_exists}");
    println!("session_directories={session_directories}");
    println!("events={}", recorder.as_ref().map_or(0, event_count));
    println!(
        "normal_dropped_full={}",
        recorder
            .as_ref()
            .map_or(0, |value| value.normal_dropped_full)
    );
    println!(
        "critical_dropped_full={}",
        recorder
            .as_ref()
            .map_or(0, |value| value.critical_dropped_full)
    );
    println!("native_events={}", observer_status.events_emitted);
    println!("native_dropped_ring={}", observer_status.dropped_ring);
    println!("native_dropped_host={}", observer_status.dropped_host);
    println!("native_dropped_pending={}", observer_status.dropped_pending);

    let _ = fs::remove_dir_all(log_root);
    Ok(())
}

fn event_count(metrics: &RecorderMetricsSnapshot) -> u64 {
    metrics.normal_enqueued + metrics.critical_enqueued
}

fn run_workload(iterations: usize) -> io::Result<WorkloadResult> {
    let payload = [0xA5_u8; BLOCK_BYTES];
    let listener = TcpListener::bind(("127.0.0.1", 0))?;
    let address = listener.local_addr()?;
    let server = thread::Builder::new()
        .name("yddr-overhead-echo".to_string())
        .spawn(move || -> io::Result<()> {
            let (mut stream, _) = listener.accept()?;
            let mut buffer = [0_u8; BLOCK_BYTES];
            for _ in 0..iterations {
                stream.read_exact(&mut buffer)?;
                stream.write_all(&buffer)?;
            }
            Ok(())
        })
        .map_err(io::Error::other)?;

    let path = unique_root("yddr-overhead-file").with_extension("bin");
    let start = Instant::now();
    let mut client = TcpStream::connect(address)?;
    client.set_nodelay(true)?;
    let mut response = [0_u8; BLOCK_BYTES];
    let mut network_latency = Vec::with_capacity(iterations);
    for _ in 0..iterations {
        let operation_start = Instant::now();
        client.write_all(&payload)?;
        client.read_exact(&mut response)?;
        if response != payload {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "loopback response did not match the request payload",
            ));
        }
        network_latency.push(elapsed_nanos(operation_start));
    }
    drop(client);

    let mut file_write_latency = Vec::with_capacity(iterations);
    let file_sync_ms;
    {
        let mut file = OpenOptions::new()
            .create(true)
            .truncate(true)
            .write(true)
            .open(&path)?;
        for _ in 0..iterations {
            let operation_start = Instant::now();
            file.write_all(&payload)?;
            file_write_latency.push(elapsed_nanos(operation_start));
        }
        let sync_start = Instant::now();
        file.sync_all()?;
        file_sync_ms = sync_start.elapsed().as_secs_f64() * 1_000.0;
    }

    let mut file_read_latency = Vec::with_capacity(iterations);
    {
        let mut file = OpenOptions::new().read(true).open(&path)?;
        for _ in 0..iterations {
            let operation_start = Instant::now();
            file.read_exact(&mut response)?;
            if response != payload {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    "file response did not match the written payload",
                ));
            }
            file_read_latency.push(elapsed_nanos(operation_start));
        }
    }
    let elapsed_ms = start.elapsed().as_secs_f64() * 1_000.0;
    server
        .join()
        .map_err(|_| io::Error::other("echo thread panicked"))??;
    let _ = fs::remove_file(path);

    Ok(WorkloadResult {
        elapsed_ms,
        bytes: (iterations * BLOCK_BYTES * 4) as u64,
        network_latency: summarize_latency(network_latency),
        file_write_latency: summarize_latency(file_write_latency),
        file_read_latency: summarize_latency(file_read_latency),
        file_sync_ms,
    })
}

fn elapsed_nanos(start: Instant) -> u64 {
    u64::try_from(start.elapsed().as_nanos()).unwrap_or(u64::MAX)
}

fn summarize_latency(mut samples: Vec<u64>) -> LatencySummary {
    samples.sort_unstable();
    LatencySummary {
        p50_us: percentile_nanos(&samples, 50) / 1_000.0,
        p95_us: percentile_nanos(&samples, 95) / 1_000.0,
        p99_us: percentile_nanos(&samples, 99) / 1_000.0,
        max_us: samples.last().copied().unwrap_or_default() as f64 / 1_000.0,
    }
}

fn percentile_nanos(samples: &[u64], percentile: usize) -> f64 {
    if samples.is_empty() {
        return 0.0;
    }
    let rank = (samples.len() * percentile).div_ceil(100);
    samples[rank.saturating_sub(1).min(samples.len() - 1)] as f64
}

fn print_latency(prefix: &str, latency: LatencySummary) {
    println!("{prefix}_p50_us={:.3}", latency.p50_us);
    println!("{prefix}_p95_us={:.3}", latency.p95_us);
    println!("{prefix}_p99_us={:.3}", latency.p99_us);
    println!("{prefix}_max_us={:.3}", latency.max_us);
}

fn signed_delta(before: u64, after: u64) -> i128 {
    i128::from(after) - i128::from(before)
}

fn count_session_directories(root: &std::path::Path) -> io::Result<usize> {
    if !root.exists() {
        return Ok(0);
    }
    Ok(fs::read_dir(root)?
        .filter_map(Result::ok)
        .filter_map(|entry| entry.file_type().ok())
        .filter(|file_type| file_type.is_dir())
        .count())
}

impl ProcessSample {
    fn capture() -> io::Result<Self> {
        // SAFETY: the current-process pseudo handle is valid for both read-only queries.
        let process = unsafe { GetCurrentProcess() };
        let mut creation = FILETIME {
            dwLowDateTime: 0,
            dwHighDateTime: 0,
        };
        let mut exit = FILETIME {
            dwLowDateTime: 0,
            dwHighDateTime: 0,
        };
        let mut kernel = FILETIME {
            dwLowDateTime: 0,
            dwHighDateTime: 0,
        };
        let mut user = FILETIME {
            dwLowDateTime: 0,
            dwHighDateTime: 0,
        };
        // SAFETY: all FILETIME pointers are valid writable buffers for the call.
        let times_ok =
            unsafe { GetProcessTimes(process, &mut creation, &mut exit, &mut kernel, &mut user) };
        if times_ok == 0 {
            return Err(io::Error::last_os_error());
        }

        // SAFETY: zero is a valid initial state for the POD C ABI structure before its size field
        // is supplied to GetProcessMemoryInfo.
        let mut counters: PROCESS_MEMORY_COUNTERS_EX = unsafe { std::mem::zeroed() };
        counters.cb = std::mem::size_of::<PROCESS_MEMORY_COUNTERS_EX>() as u32;
        // SAFETY: the extended structure begins with PROCESS_MEMORY_COUNTERS and is sized
        // correctly, which is the documented way to obtain PrivateUsage.
        let memory_ok = unsafe {
            GetProcessMemoryInfo(
                process,
                &mut counters as *mut PROCESS_MEMORY_COUNTERS_EX as *mut PROCESS_MEMORY_COUNTERS,
                std::mem::size_of::<PROCESS_MEMORY_COUNTERS_EX>() as u32,
            )
        };
        if memory_ok == 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(Self {
            user_100ns: filetime_value(user),
            kernel_100ns: filetime_value(kernel),
            working_set_bytes: counters.WorkingSetSize as u64,
            private_bytes: counters.PrivateUsage as u64,
        })
    }
}

fn filetime_value(value: FILETIME) -> u64 {
    (u64::from(value.dwHighDateTime) << 32) | u64::from(value.dwLowDateTime)
}

fn elapsed_cpu_millis(before: u64, after: u64) -> f64 {
    after.saturating_sub(before) as f64 / 10_000.0
}

fn unique_root(prefix: &str) -> std::path::PathBuf {
    let timestamp = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .expect("system clock should be after epoch")
        .as_nanos();
    env::temp_dir().join(format!("{prefix}-{}-{timestamp}", std::process::id()))
}

#[cfg(test)]
mod tests {
    use super::run_workload;
    use super::summarize_latency;

    #[test]
    fn latency_summary_uses_nearest_rank_percentiles() {
        let summary = summarize_latency(vec![1_000, 2_000, 3_000, 4_000, 5_000]);
        assert_eq!(summary.p50_us, 3.0);
        assert_eq!(summary.p95_us, 5.0);
        assert_eq!(summary.p99_us, 5.0);
        assert_eq!(summary.max_us, 5.0);
    }

    #[test]
    fn loopback_and_file_workload_preserves_payloads() {
        let result = run_workload(8).expect("fixed probe workload should succeed");
        assert_eq!(result.bytes, 8 * super::BLOCK_BYTES as u64 * 4);
        assert!(result.elapsed_ms >= 0.0);
    }
}
