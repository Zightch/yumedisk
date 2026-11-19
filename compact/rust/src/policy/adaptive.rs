//! 发送端在线策略：按桶学 saving_ratio 和 cpu_per_byte，用当前带宽估计选码。
//!
//! 它不分类、不编码、不读链路参数；调用方传入桶名、原始长度和编码结果。
//! 桶名由调用方固定，数量不超过 `MAX_BUCKETS`，状态大小有界。

use std::collections::HashMap;

use crate::codec::Codec;

const SAVING_RADIUS: f64 = 0.25;
const CPU_RADIUS: f64 = 0.5;
const MARGIN_RATIO: f64 = 0.01;
const EXPLORE_EVERY: u32 = 256;
const DISCOUNT: f64 = 0.95;
const ALPHA: f64 = 0.05;
const DEFAULT_GBPS: f64 = 0.1;
const MAX_BUCKETS: usize = 256;
const BANDWIDTH_LAG: f64 = 0.1;
const BANDWIDTH_JUMP: f64 = 4.0;
const STALE_FRAMES: u32 = 4;
const MIN_SAMPLE_BYTES: usize = 4 * 1024;

const ARMS: [Codec; 3] = [Codec::Zstd1, Codec::Zstd3, Codec::ZstdHigh];

/// 从一次完整 frame 的写入耗时估计链路带宽。
///
/// 只接受至少 4 KiB、至少 1 µs 的样本；首样本直接采用，之后按 10% 更新。
/// 连续两帧出现 4 倍以上变化时直接跳到新样本，避免链路切换后 EWMA 拖尾。
#[derive(Debug, Default)]
pub struct BandwidthEstimator {
    gbps: f64,
    samples: u32,
    large: u32,
    frames: u32,
    last_sample: u32,
}

impl BandwidthEstimator {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn observe(&mut self, bytes: usize, busy_ns: i64) {
        self.frames = self.frames.saturating_add(1);
        if bytes < MIN_SAMPLE_BYTES || busy_ns < 1_000 {
            return;
        }
        let sample = (8.0 * bytes as f64 / busy_ns as f64).clamp(0.001, 100.0);
        if self.samples == 0 {
            self.gbps = sample;
            self.large = 0;
        } else if sample > self.gbps * BANDWIDTH_JUMP || sample * BANDWIDTH_JUMP < self.gbps {
            self.large += 1;
            if self.large >= 2 {
                self.gbps = sample;
                self.large = 0;
            }
        } else {
            self.large = 0;
            self.gbps = (1.0 - BANDWIDTH_LAG) * self.gbps + BANDWIDTH_LAG * sample;
        }
        self.samples += 1;
        self.last_sample = self.frames;
    }

    /// 最近 `threshold` 帧都没有采到有效带宽样本。
    pub fn stale(&self, threshold: u32) -> bool {
        self.samples == 0 || self.frames.saturating_sub(self.last_sample) > threshold
    }

    pub fn gbps(&self) -> f64 {
        if self.samples == 0 {
            DEFAULT_GBPS
        } else {
            self.gbps
        }
    }
}

/// 带宽未知时按三条带宽列的最小最大后悔值兜底。
fn minimax_code(b: &AdaptiveBucket) -> Option<Codec> {
    const BANDS: [f64; 3] = [1.0, 0.1, 0.02];
    let mut arms: Vec<(Codec, f64, f64, bool)> = vec![(Codec::Raw, 0.0, 0.0, true)];
    for (index, code) in ARMS.iter().enumerate() {
        let arm = &b.arms[index];
        arms.push((*code, arm.saving, arm.cpu, arm.n > 0.0));
    }
    let mut best = Codec::Raw;
    let mut best_regret = f64::INFINITY;
    let mut found = false;
    for &(code, saving, cpu, ok) in &arms {
        if !ok {
            continue;
        }
        if code != Codec::Raw {
            found = true;
        }
        let mut worst: f64 = 0.0;
        for band in BANDS {
            let cost = 8.0 * (1.0 - saving) / band + cpu;
            let mut lowest = 8.0 / band;
            for &(_, other_saving, other_cpu, other_ok) in &arms {
                if !other_ok {
                    continue;
                }
                let value = 8.0 * (1.0 - other_saving) / band + other_cpu;
                if value < lowest {
                    lowest = value;
                }
            }
            if lowest > 0.0 {
                let regret = cost / lowest - 1.0;
                if regret > worst {
                    worst = regret;
                }
            }
        }
        if worst < best_regret {
            best_regret = worst;
            best = code;
        }
    }
    if found { Some(best) } else { None }
}

/// 按桶维护三个压缩码的 EWMA，并按带宽估计选码。
///
/// 一个发送端持有一个，不跨盘复用；不做锁，调用方串行使用。
#[derive(Debug, Default)]
pub struct AdaptivePolicy {
    buckets: HashMap<String, AdaptiveBucket>,
    bandwidth: BandwidthEstimator,
    calls: u32,
    explorations: u32,
}

#[derive(Debug, Clone, Copy)]
struct AdaptiveBucket {
    arms: [AdaptiveArm; 3],
    current: Codec,
}

impl AdaptiveBucket {
    fn new() -> Self {
        Self {
            arms: [AdaptiveArm::default(); 3],
            current: Codec::Raw,
        }
    }
}

#[derive(Debug, Clone, Copy, Default)]
struct AdaptiveArm {
    n: f64,
    saving: f64,
    cpu: f64,
}

impl AdaptivePolicy {
    pub fn new() -> Self {
        Self::default()
    }

    /// 让带宽估计吃一帧的实际字节数和写入耗时。
    pub fn observe_write(&mut self, bytes: usize, busy_ns: i64) {
        self.bandwidth.observe(bytes, busy_ns);
    }

    pub fn bandwidth_gbps(&self) -> f64 {
        self.bandwidth.gbps()
    }

    pub fn explorations(&self) -> u32 {
        self.explorations
    }

    /// 用离线表的均值和伪计数初始化一个桶，给冷启动用。
    pub fn seed(&mut self, bucket: &str, code: Codec, saving: f64, cpu: f64, n: f64) {
        if n <= 0.0 {
            return;
        }
        let Some(index) = arm_index(code) else {
            return;
        };
        let Some(b) = self.bucket_mut(bucket) else {
            return;
        };
        let arm = &mut b.arms[index];
        arm.n = n;
        arm.saving = saving;
        arm.cpu = cpu;
    }

    /// 选择这次要尝试的压缩码。返回 `Raw` 时调用方直接发原始字节。
    pub fn choose(&mut self, bucket: &str, raw_len: usize) -> Codec {
        if raw_len < 1024 {
            return Codec::Raw;
        }
        self.calls += 1;
        let stale = self.bandwidth.stale(STALE_FRAMES);
        let bps = self.bandwidth.gbps();
        let explore = self.calls % EXPLORE_EVERY == 0;
        let (chosen, explored) = {
            let Some(b) = self.bucket_mut(bucket) else {
                return Codec::Raw;
            };
            if stale {
                if let Some(code) = minimax_code(b) {
                    return code;
                }
            }
            let mut ucb = [0.0; 3];
            let mut lcb = [0.0; 3];
            for index in 0..3 {
                let arm = &b.arms[index];
                let radius = SAVING_RADIUS / (1.0 + arm.n).sqrt();
                let cpu_radius = CPU_RADIUS / (1.0 + arm.n).sqrt();
                ucb[index] = 8.0 * (arm.saving + radius) / bps - (arm.cpu - cpu_radius);
                lcb[index] = 8.0 * (arm.saving - radius) / bps - (arm.cpu + cpu_radius);
            }
            let best = best_index(&lcb);
            if explore {
                (ARMS[best_index(&ucb)], true)
            } else {
                let margin = MARGIN_RATIO * 8.0 / bps;
                match arm_index(b.current) {
                    None => {
                        if lcb[best] > margin {
                            (ARMS[best], false)
                        } else {
                            (Codec::Raw, false)
                        }
                    }
                    Some(current) => {
                        if lcb[best] > lcb[current] + margin && lcb[best] > margin {
                            (ARMS[best], false)
                        } else if lcb[current] < -margin {
                            (Codec::Raw, false)
                        } else {
                            (ARMS[current], false)
                        }
                    }
                }
            }
        };
        if explored {
            self.explorations += 1;
        }
        chosen
    }

    /// 记录一次已经完成的尝试。`body_len` 是收益线回退之后的实际 body。
    pub fn observe(
        &mut self,
        bucket: &str,
        code: Codec,
        raw_len: usize,
        body_len: usize,
        encode_ns: i64,
    ) {
        if raw_len == 0 {
            return;
        }
        let Some(b) = self.bucket_mut(bucket) else {
            return;
        };
        if code == Codec::Raw {
            b.current = Codec::Raw;
            return;
        }
        let Some(index) = arm_index(code) else {
            return;
        };
        let saving = ((raw_len as f64 - body_len as f64) / raw_len as f64).clamp(0.0, 1.0);
        let cpu = (encode_ns.max(0) as f64 / raw_len as f64).max(0.0);
        let arm = &mut b.arms[index];
        if arm.n == 0.0 {
            arm.n = 1.0;
            arm.saving = saving;
            arm.cpu = cpu;
        } else {
            arm.n = DISCOUNT * arm.n + 1.0;
            arm.saving = (1.0 - ALPHA) * arm.saving + ALPHA * saving;
            arm.cpu = (1.0 - ALPHA) * arm.cpu + ALPHA * cpu;
        }
        b.current = code;
    }

    fn bucket_mut(&mut self, name: &str) -> Option<&mut AdaptiveBucket> {
        if !self.buckets.contains_key(name) && self.buckets.len() >= MAX_BUCKETS {
            return None;
        }
        Some(
            self.buckets
                .entry(name.to_string())
                .or_insert_with(AdaptiveBucket::new),
        )
    }
}

fn arm_index(code: Codec) -> Option<usize> {
    match code {
        Codec::Zstd1 => Some(0),
        Codec::Zstd3 => Some(1),
        Codec::ZstdHigh => Some(2),
        _ => None,
    }
}

fn best_index(values: &[f64; 3]) -> usize {
    let mut best = 0;
    for index in 1..3 {
        if values[index] > values[best] {
            best = index;
        }
    }
    best
}

#[cfg(test)]
mod tests {
    use super::{AdaptivePolicy, BandwidthEstimator};
    use crate::codec::Codec;

    fn new_test_policy(gbps: f64) -> AdaptivePolicy {
        let mut policy = AdaptivePolicy::new();
        policy.observe_write(32768, (8.0 * 32768.0 / gbps) as i64);
        policy
    }

    #[test]
    fn bandwidth_estimator_converges() {
        let mut estimator = BandwidthEstimator::new();
        assert!((estimator.gbps() - 0.1).abs() < 1e-9);
        estimator.observe(10000, 80000);
        assert!((estimator.gbps() - 1.0).abs() < 1e-9);
        for _ in 0..100 {
            estimator.observe(10000, 80000);
        }
        assert!((estimator.gbps() - 1.0).abs() < 1e-6);
    }

    #[test]
    fn bandwidth_estimator_ignores_one_outlier() {
        let mut estimator = BandwidthEstimator::new();
        for _ in 0..20 {
            estimator.observe(10000, 80000);
        }
        estimator.observe(10000, 8000000);
        assert!(estimator.gbps() > 0.9);
    }

    #[test]
    fn bandwidth_estimator_jumps_on_two_large_samples() {
        let mut estimator = BandwidthEstimator::new();
        for _ in 0..20 {
            estimator.observe(10000, 80000);
        }
        estimator.observe(10000, 4000000);
        estimator.observe(10000, 4000000);
        assert!(estimator.gbps() < 0.03);
    }

    #[test]
    fn bandwidth_estimator_smooths_small_changes() {
        let mut estimator = BandwidthEstimator::new();
        for _ in 0..20 {
            estimator.observe(10000, 80000);
        }
        estimator.observe(10000, 160000);
        assert!(estimator.gbps() > 0.9);
    }

    #[test]
    fn bandwidth_estimator_ignores_small_samples() {
        let mut estimator = BandwidthEstimator::new();
        estimator.observe(4 * 1024 - 1, 1000);
        estimator.observe(4 * 1024, 999);
        assert!((estimator.gbps() - 0.1).abs() < 1e-9);
        estimator.observe(4 * 1024, 1000);
        assert!(estimator.gbps() > 1.0);
    }

    #[test]
    fn policy_picks_zstd1_when_it_pays() {
        let mut policy = new_test_policy(1.0);
        for _ in 0..10 {
            policy.observe("b", Codec::Zstd1, 32768, 2048, 32768);
        }
        assert_eq!(policy.choose("b", 32768), Codec::Zstd1);
    }

    #[test]
    fn policy_returns_raw_when_compression_is_slow() {
        let mut policy = new_test_policy(1.0);
        for _ in 0..10 {
            policy.observe("b", Codec::Zstd1, 32768, 32500, 32768 * 5);
        }
        assert_eq!(policy.choose("b", 32768), Codec::Raw);
    }

    #[test]
    fn estimator_staleness() {
        let mut estimator = BandwidthEstimator::new();
        assert!(estimator.stale(4));
        estimator.observe(16384, 131072);
        assert!(!estimator.stale(4));
        for _ in 0..4 {
            estimator.observe(64, 1_000);
        }
        assert!(!estimator.stale(4));
        estimator.observe(64, 1_000);
        assert!(estimator.stale(4));
    }

    #[test]
    fn policy_falls_back_to_minimax_when_stale() {
        let mut policy = AdaptivePolicy::new();
        policy.seed("b", Codec::Zstd1, 0.4, 1.0, 8.0);
        policy.seed("b", Codec::Zstd3, 0.45, 6.0, 8.0);
        assert_eq!(policy.choose("b", 32768), Codec::Zstd1);
    }

    #[test]
    fn policy_uses_bandwidth() {
        let mut low = new_test_policy(0.02);
        let mut high = new_test_policy(1.0);
        for _ in 0..10 {
            low.observe("b", Codec::Zstd1, 32768, 22937, 32768 * 3);
            high.observe("b", Codec::Zstd1, 32768, 22937, 32768 * 3);
        }
        assert_eq!(low.choose("b", 32768), Codec::Zstd1);
        assert_eq!(high.choose("b", 32768), Codec::Raw);
    }

    #[test]
    fn policy_explores_on_a_token() {
        let mut policy = AdaptivePolicy::new();
        for _ in 0..255 {
            assert_eq!(policy.choose("b", 32768), Codec::Raw);
        }
        assert_eq!(policy.choose("b", 32768), Codec::Zstd1);
        assert_eq!(policy.choose("b", 32768), Codec::Raw);
        assert_eq!(policy.explorations(), 1);
    }

    #[test]
    fn policy_adapts_to_content_shift() {
        let mut policy = new_test_policy(1.0);
        for _ in 0..20 {
            policy.observe("b", Codec::Zstd1, 32768, 3277, 32768);
        }
        assert_eq!(policy.choose("b", 32768), Codec::Zstd1);
        for _ in 0..100 {
            policy.observe("b", Codec::Zstd1, 32768, 32768, 32768 * 5);
        }
        assert_eq!(policy.choose("b", 32768), Codec::Raw);
    }

    #[test]
    fn policy_seeds_and_keeps_buckets_separate() {
        let mut policy = new_test_policy(1.0);
        policy.seed("a", Codec::Zstd1, 0.9, 1.0, 8.0);
        policy.seed("b", Codec::Zstd1, 0.0, 10.0, 8.0);
        assert_eq!(policy.choose("a", 32768), Codec::Zstd1);
        assert_eq!(policy.choose("b", 32768), Codec::Raw);
    }

    #[test]
    fn policy_switches_to_better_arm() {
        let mut policy = new_test_policy(1.0);
        policy.observe("b", Codec::Zstd1, 32768, 30000, 32768 * 3);
        policy.seed("b", Codec::Zstd3, 0.9, 1.0, 8.0);
        assert_eq!(policy.choose("b", 32768), Codec::Zstd3);
    }

    #[test]
    fn policy_keeps_short_payloads_raw() {
        let mut policy = AdaptivePolicy::new();
        assert_eq!(policy.choose("b", 512), Codec::Raw);
    }
}
