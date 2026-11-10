//! 发送方向的 TCP 容量估计：定期读 cwnd/RTT，折算成 Kbps。
//!
//! busy-time 估计读的是“当前吞吐”，会被排队/背压拖低；cwnd/RTT 读的是
//! 发送端眼里的路径容量，适合压缩选列。拿不到 TCP_INFO 时保持 0，调用方
//! 继续用 busy-time。

use std::net::TcpStream;
use std::sync::Weak;
use std::sync::atomic::Ordering;
use std::time::Duration;

use super::TransportRuntimeDiagnostics;

const SAMPLE_INTERVAL: Duration = Duration::from_millis(250);
const MAX_GBPS: f64 = 100.0;

pub(super) fn spawn_sampler(stream: TcpStream, diagnostics: Weak<TransportRuntimeDiagnostics>) {
    let _ = std::thread::Builder::new()
        .name("net-capacity".to_string())
        .spawn(move || {
            let log_enabled = std::env::var_os("YUMEDISK_CAPACITY_LOG").is_some();
            let mut ticks = 0u32;
            loop {
                std::thread::sleep(SAMPLE_INTERVAL);
                let Some(diagnostics) = diagnostics.upgrade() else {
                    return;
                };
                let sample = read_capacity_kbps(&stream);
                if let Some(kbps) = sample {
                    diagnostics.capacity_kbps.store(kbps, Ordering::Release);
                }
                ticks += 1;
                if log_enabled && ticks % 8 == 0 {
                    eprintln!(
                        "capacity tick={} sample={:?} busy_kbps={}",
                        ticks,
                        sample,
                        diagnostics.bandwidth_kbps.load(Ordering::Acquire)
                    );
                }
            }
        });
}

fn capacity_kbps_from_cwnd_rtt(cwnd: u64, rtt_us: u32) -> Option<u64> {
    if cwnd == 0 || rtt_us == 0 {
        return None;
    }
    // cwnd 字节 * 8 bit / RTT 微秒 -> Gbps = cwnd*8/(rtt*1000)。
    let gbps = (cwnd as f64) * 8.0 / ((rtt_us as f64) * 1000.0);
    if !gbps.is_finite() || gbps <= 0.0 {
        return None;
    }
    Some((gbps.min(MAX_GBPS) * 1_000_000.0) as u64)
}

#[cfg(target_os = "windows")]
fn read_capacity_kbps(stream: &TcpStream) -> Option<u64> {
    use std::os::windows::io::AsRawSocket;
    use windows_sys::Win32::Networking::WinSock::WSAIoctl;

    // SIO_TCP_INFO = _WSAIOW(IOC_VENDOR, 39)；输入是 DWORD 版本号（v0=0），
    // 输出 88 字节 TCP_INFO_v0；RttUs 在 +20，Cwnd 在 +32。
    const SIO_TCP_INFO: u32 = 0xD8000027;
    const TCP_INFO_V0_SIZE: usize = 88;
    const RTT_US_OFFSET: usize = 20;
    const CWND_OFFSET: usize = 32;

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
    if status != 0 || (returned as usize) < CWND_OFFSET + 4 {
        return None;
    }
    let rtt_us = u32::from_ne_bytes(buffer[RTT_US_OFFSET..RTT_US_OFFSET + 4].try_into().ok()?);
    let cwnd = u32::from_ne_bytes(buffer[CWND_OFFSET..CWND_OFFSET + 4].try_into().ok()?);
    capacity_kbps_from_cwnd_rtt(cwnd as u64, rtt_us)
}

#[cfg(target_os = "linux")]
fn read_capacity_kbps(stream: &TcpStream) -> Option<u64> {
    use std::os::fd::AsRawFd;

    let mut info: libc::tcp_info = unsafe { std::mem::zeroed() };
    let mut length = std::mem::size_of::<libc::tcp_info>() as libc::socklen_t;
    let status = unsafe {
        libc::getsockopt(
            stream.as_raw_fd(),
            libc::IPPROTO_TCP,
            libc::TCP_INFO,
            &mut info as *mut _ as *mut libc::c_void,
            &mut length,
        )
    };
    if status != 0 {
        return None;
    }
    // Linux 的 tcpi_snd_cwnd 是报文段数；乘以 MSS 换成字节。
    let cwnd_bytes = info.tcpi_snd_cwnd as u64 * info.tcpi_snd_mss as u64;
    capacity_kbps_from_cwnd_rtt(cwnd_bytes, info.tcpi_rtt)
}

#[cfg(not(any(target_os = "windows", target_os = "linux")))]
fn read_capacity_kbps(_stream: &TcpStream) -> Option<u64> {
    None
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn converts_cwnd_rtt_to_kbps() {
        // 64 KiB cwnd / 1 ms = 0.524288 Gbps = 524288 Kbps。
        assert_eq!(capacity_kbps_from_cwnd_rtt(65_536, 1_000), Some(524_288));
        assert_eq!(capacity_kbps_from_cwnd_rtt(0, 1_000), None);
        assert_eq!(capacity_kbps_from_cwnd_rtt(65_536, 0), None);
    }

    #[test]
    fn reads_capacity_from_loopback() {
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
        stream.write_all(&[0u8; 512]).expect("write");
        std::thread::sleep(Duration::from_millis(50));
        let capacity = read_capacity_kbps(&stream);
        handle.join().expect("peer");
        if let Some(kbps) = capacity {
            assert!(kbps > 0);
        }
    }
}
