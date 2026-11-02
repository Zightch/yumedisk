use serde::{Deserialize, Serialize};

/// 一条用于时间模型的链路。座子不发真实流量。
#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct LinkProfile {
    pub name: String,
    pub bandwidth_bps: u64,
    pub rtt_us: u64,
}

impl LinkProfile {
    pub fn transfer_ns(&self, bytes: usize) -> f64 {
        if self.bandwidth_bps == 0 {
            return f64::INFINITY;
        }
        bytes as f64 * 8.0 * 1e9 / self.bandwidth_bps as f64
    }

    pub fn rtt_ns(&self) -> f64 {
        self.rtt_us as f64 * 1_000.0
    }

    /// 单请求时间：编码 + 传输 + RTT + 解码。
    pub fn request_ns(&self, encode_ns: f64, decode_ns: f64, wire_bytes: usize) -> f64 {
        encode_ns + self.transfer_ns(wire_bytes) + self.rtt_ns() + decode_ns
    }
}

/// 默认链路档位，从本机到高延迟弱网。
pub fn link_profiles() -> Vec<LinkProfile> {
    vec![
        LinkProfile {
            name: "lan".into(),
            bandwidth_bps: 1_000_000_000,
            rtt_us: 200,
        },
        LinkProfile {
            name: "broadband".into(),
            bandwidth_bps: 100_000_000,
            rtt_us: 20_000,
        },
        LinkProfile {
            name: "mobile".into(),
            bandwidth_bps: 20_000_000,
            rtt_us: 50_000,
        },
        LinkProfile {
            name: "poor".into(),
            bandwidth_bps: 5_000_000,
            rtt_us: 120_000,
        },
    ]
}

/// 压缩开始划算的链路带宽。
///
/// `saved_bits / (encode_ns + decode_ns)`。链路带宽高于这个值时，
/// 省下的传输时间不足以抵消编解码时间。
pub fn break_even_bps(
    raw_bytes: usize,
    wire_bytes: usize,
    encode_ns: f64,
    decode_ns: f64,
) -> Option<f64> {
    let saved = raw_bytes.checked_sub(wire_bytes)?;
    if saved == 0 {
        return None;
    }
    let cpu_ns = encode_ns + decode_ns;
    if cpu_ns <= 0.0 {
        return None;
    }
    Some(saved as f64 * 8.0 * 1e9 / cpu_ns)
}
