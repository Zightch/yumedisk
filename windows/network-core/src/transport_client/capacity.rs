//! 发送方向的链路信号：已交付字节速率的滑动窗口最大值。
//!
//! 不用 cwnd/RTT：cwnd 会被队列膨胀撑大，也会在 app-limited 时停在小值。
//! 已交付字节（Linux `tcpi_bytes_acked`，Windows `TCP_INFO_v0.BytesOut`）
//! 的差分速率是实际穿过瓶颈的速率，对 bufferbloat 稳健。窗口取 20 秒
//! （80 个 250 ms 槽），让顺序阶段的速率覆盖随后的随机阶段。
//!
//! 拿不到计数器时保持 0，调用方走静态表兜底列。

use std::net::TcpStream;
use std::sync::Weak;
use std::sync::atomic::Ordering;
use std::time::Duration;
use std::time::Instant;

use super::TransportRuntimeDiagnostics;

const SAMPLE_INTERVAL: Duration = Duration::from_millis(100);
const WINDOW_SLOTS: usize = 200;
const MAX_GBPS: f64 = 100.0;

pub(super) fn spawn_sampler(stream: TcpStream, diagnostics: Weak<TransportRuntimeDiagnostics>) {
    let log_enabled = std::env::var_os("YUMEDISK_CAPACITY_LOG").is_some();
    let _ = std::thread::Builder::new()
        .name("net-delivered".to_string())
        .spawn(move || {
            let mut slots = [0u64; WINDOW_SLOTS];
            let mut next = 0;
            let mut baseline: Option<(u64, Instant)> = None;
            let mut ticks = 0u32;
            loop {
                std::thread::sleep(SAMPLE_INTERVAL);
                let Some(diagnostics) = diagnostics.upgrade() else {
                    return;
                };
                let current = read_delivered_bytes(&stream);
                let rate_kbps = match (current, baseline) {
                    (Some(bytes), Some((previous, at))) if bytes >= previous => {
                        delivered_kbps(bytes - previous, at.elapsed())
                    }
                    _ => 0,
                };
                baseline = current.map(|bytes| (bytes, Instant::now()));

                slots[next] = rate_kbps.min((MAX_GBPS * 1_000_000.0) as u64);
                next = (next + 1) % WINDOW_SLOTS;
                let window_kbps = slots.iter().copied().max().unwrap_or(0);
                diagnostics
                    .capacity_kbps
                    .store(window_kbps, Ordering::Release);

                ticks += 1;
                if log_enabled && ticks % 8 == 0 {
                    eprintln!(
                        "delivered rate_kbps={} window_kbps={} busy_kbps={}",
                        rate_kbps,
                        window_kbps,
                        diagnostics.bandwidth_kbps.load(Ordering::Acquire)
                    );
                }
            }
        });
}

/// 把“增量字节 + 耗时”折算成 Kbps：bits/µs = Mbit/s，再乘 1000。
fn delivered_kbps(delta_bytes: u64, elapsed: Duration) -> u64 {
    let elapsed_us = elapsed.as_micros();
    if elapsed_us == 0 || delta_bytes == 0 {
        return 0;
    }
    let kbps = (delta_bytes as u128 * 8 * 1000) / elapsed_us;
    kbps.min((MAX_GBPS * 1_000_000.0) as u128) as u64
}

#[cfg(target_os = "windows")]
fn read_delivered_bytes(stream: &TcpStream) -> Option<u64> {
    use std::os::windows::io::AsRawSocket;
    use windows_sys::Win32::Networking::WinSock::WSAIoctl;

    // SIO_TCP_INFO = _WSAIOW(IOC_VENDOR, 39)；输入是 DWORD 版本号（v0=0），
    // 输出 88 字节 TCP_INFO_v0；BytesOut 是 +48 的 ULONG64。
    const SIO_TCP_INFO: u32 = 0xD8000027;
    const TCP_INFO_V0_SIZE: usize = 88;
    const BYTES_OUT_OFFSET: usize = 48;

    let mut buffer = [0u8; TCP_INFO_V0_SIZE];
    let version: u32 = 0;
    let mut returned: u32 = 0;
    let status = unsafe {
        WSAIoctl(
            stream.as_raw_socket() as usize,
            SIO_TCP_INFO,
            &version as *const u32 as *const _,
            4,
            buffer.as_mut_ptr() as *mut _,
            buffer.len() as u32,
            &mut returned,
            std::ptr::null_mut(),
            None,
        )
    };
    if status != 0 || (returned as usize) < BYTES_OUT_OFFSET + 8 {
        return None;
    }
    Some(u64::from_ne_bytes(
        buffer[BYTES_OUT_OFFSET..BYTES_OUT_OFFSET + 8]
            .try_into()
            .ok()?,
    ))
}

#[cfg(target_os = "linux")]
fn read_delivered_bytes(stream: &TcpStream) -> Option<u64> {
    use std::os::fd::AsRawFd;

    // struct tcp_info 只追加：bytes_acked 在 104 字节之后，偏移 120。
    const TCP_INFO_BYTES_ACKED_OFFSET: usize = 120;
    let mut buffer = [0u8; 256];
    let mut length = buffer.len() as libc::socklen_t;
    let status = unsafe {
        libc::getsockopt(
            stream.as_raw_fd(),
            libc::IPPROTO_TCP,
            libc::TCP_INFO,
            buffer.as_mut_ptr() as *mut libc::c_void,
            &mut length,
        )
    };
    if status != 0 || (length as usize) < TCP_INFO_BYTES_ACKED_OFFSET + 8 {
        return None;
    }
    Some(u64::from_ne_bytes(
        buffer[TCP_INFO_BYTES_ACKED_OFFSET..TCP_INFO_BYTES_ACKED_OFFSET + 8]
            .try_into()
            .ok()?,
    ))
}

#[cfg(not(any(target_os = "windows", target_os = "linux")))]
fn read_delivered_bytes(_stream: &TcpStream) -> Option<u64> {
    None
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn converts_delivered_bytes_to_kbps() {
        // 1 MiB in 1 s = 8.388608 Mbit/s = 8388 Kbps（整数除法）。
        assert_eq!(delivered_kbps(1024 * 1024, Duration::from_secs(1)), 8_388);
        assert_eq!(delivered_kbps(0, Duration::from_secs(1)), 0);
        assert_eq!(delivered_kbps(1024, Duration::ZERO), 0);
    }

    #[test]
    fn reads_delivered_bytes_from_loopback() {
        use std::io::Read;
        use std::io::Write;

        let listener = std::net::TcpListener::bind("127.0.0.1:0").expect("bind");
        let address = listener.local_addr().expect("addr");
        let handle = std::thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept");
            let mut buffer = [0u8; 64];
            let _ = stream.read(&mut buffer);
            std::thread::sleep(Duration::from_millis(100));
        });
        let mut stream = TcpStream::connect(address).expect("connect");
        let first = read_delivered_bytes(&stream);
        stream.write_all(&[0u8; 4096]).expect("write");
        std::thread::sleep(Duration::from_millis(50));
        let second = read_delivered_bytes(&stream);
        handle.join().expect("peer");
        if let (Some(first), Some(second)) = (first, second) {
            assert!(second > first);
        }
    }
}
