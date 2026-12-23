//! Experimental adaptive selection and bandwidth model.
use crate::wire::{CODEC_RAW, CODEC_ZSTD_HIGH, CODEC_ZSTD1, CODEC_ZSTD3};
use std::collections::HashMap;

const ADAPTIVE_SAVING_RADIUS: f64 = 0.25;
const ADAPTIVE_CPU_RADIUS: f64 = 0.5;
const ADAPTIVE_MARGIN_RATIO: f64 = 0.01;
const ADAPTIVE_EXPLORE_EVERY: usize = 256;
const ADAPTIVE_DISCOUNT: f64 = 0.95;
const ADAPTIVE_ALPHA: f64 = 0.05;
const ADAPTIVE_DEFAULT_GBPS: f64 = 0.1;
const ADAPTIVE_MAX_BUCKETS: usize = 256;
const ADAPTIVE_BANDWIDTH_LAG: f64 = 0.1;
const ADAPTIVE_BANDWIDTH_JUMP: f64 = 4.0;
const ADAPTIVE_STALE_FRAMES: usize = 4;
const BANDWIDTH_SAMPLE_FLOOR_BYTES: usize = 4 * 1024;

const ADAPTIVE_ARMS: [u8; 3] = [CODEC_ZSTD1, CODEC_ZSTD3, CODEC_ZSTD_HIGH];

/// Estimates bandwidth (Gbps) from complete-frame write timings.
#[derive(Debug, Default)]
pub struct BandwidthEstimator {
    gbps: f64,
    samples: usize,
    large: usize,
    frames: usize,
    last_sample: usize,
}

impl BandwidthEstimator {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn observe(&mut self, bytes: usize, busy_ns: i64) {
        self.frames += 1;
        if bytes < BANDWIDTH_SAMPLE_FLOOR_BYTES || busy_ns < 1_000 {
            return;
        }
        let mut sample = 8.0 * bytes as f64 / busy_ns as f64;
        sample = sample.clamp(0.001, 100.0);
        if self.samples == 0 {
            self.gbps = sample;
            self.large = 0;
        } else if sample > self.gbps * ADAPTIVE_BANDWIDTH_JUMP
            || sample * ADAPTIVE_BANDWIDTH_JUMP < self.gbps
        {
            self.large += 1;
            if self.large >= 2 {
                self.gbps = sample;
                self.large = 0;
            }
        } else {
            self.large = 0;
            self.gbps =
                (1.0 - ADAPTIVE_BANDWIDTH_LAG) * self.gbps + ADAPTIVE_BANDWIDTH_LAG * sample;
        }
        self.samples += 1;
        self.last_sample = self.frames;
    }

    pub fn stale(&self, threshold: usize) -> bool {
        self.samples == 0 || self.frames.saturating_sub(self.last_sample) > threshold
    }

    pub fn gbps(&self) -> f64 {
        if self.samples == 0 {
            ADAPTIVE_DEFAULT_GBPS
        } else {
            self.gbps
        }
    }
}

#[derive(Debug, Clone, Copy, Default)]
struct AdaptiveArm {
    n: f64,
    saving: f64,
    cpu: f64,
}

#[derive(Debug, Clone, Copy)]
struct AdaptiveBucket {
    arms: [AdaptiveArm; 3],
    current: u8,
}

impl Default for AdaptiveBucket {
    fn default() -> Self {
        Self {
            arms: [AdaptiveArm::default(); 3],
            current: CODEC_RAW,
        }
    }
}

/// Bucketed online policy; callers use it serially.
#[derive(Debug, Default)]
pub struct AdaptivePolicy {
    buckets: HashMap<String, AdaptiveBucket>,
    bandwidth: BandwidthEstimator,
    calls: usize,
    explorations: usize,
}

impl AdaptivePolicy {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn observe_write(&mut self, bytes: usize, busy_ns: i64) {
        self.bandwidth.observe(bytes, busy_ns);
    }

    pub fn bandwidth_gbps(&self) -> f64 {
        self.bandwidth.gbps()
    }

    pub fn explorations(&self) -> usize {
        self.explorations
    }

    pub fn seed(&mut self, bucket: &str, code: u8, saving: f64, cpu: f64, n: f64) {
        if n <= 0.0 {
            return;
        }
        let Some(index) = adaptive_arm_index(code) else {
            return;
        };
        let Some(entry) = self.bucket_mut(bucket) else {
            return;
        };
        entry.arms[index] = AdaptiveArm { n, saving, cpu };
    }

    pub fn choose(&mut self, bucket: &str, raw_len: usize) -> u8 {
        if raw_len < 1024 {
            return CODEC_RAW;
        }
        self.calls += 1;
        let entry = match self.bucket_mut(bucket) {
            Some(entry) => *entry,
            None => return CODEC_RAW,
        };
        if self.bandwidth.stale(ADAPTIVE_STALE_FRAMES) {
            if let Some(code) = minimax_code(&entry) {
                return code;
            }
        }
        let bps = self.bandwidth.gbps();
        let mut ucb = [0.0f64; 3];
        let mut lcb = [0.0f64; 3];
        for index in 0..3 {
            let arm = entry.arms[index];
            let radius = ADAPTIVE_SAVING_RADIUS / (1.0 + arm.n).sqrt();
            let cpu_radius = ADAPTIVE_CPU_RADIUS / (1.0 + arm.n).sqrt();
            ucb[index] = 8.0 * (arm.saving + radius) / bps - (arm.cpu - cpu_radius);
            lcb[index] = 8.0 * (arm.saving - radius) / bps - (arm.cpu + cpu_radius);
        }
        if self.calls % ADAPTIVE_EXPLORE_EVERY == 0 {
            self.explorations += 1;
            return ADAPTIVE_ARMS[best_index(&ucb)];
        }
        let margin = ADAPTIVE_MARGIN_RATIO * 8.0 / bps;
        let current = adaptive_arm_index(entry.current);
        let best = best_index(&lcb);
        let Some(current) = current else {
            if lcb[best] > margin {
                return ADAPTIVE_ARMS[best];
            }
            return CODEC_RAW;
        };
        if lcb[best] > lcb[current] + margin && lcb[best] > margin {
            return ADAPTIVE_ARMS[best];
        }
        if lcb[current] < -margin {
            return CODEC_RAW;
        }
        ADAPTIVE_ARMS[current]
    }

    pub fn observe(
        &mut self,
        bucket: &str,
        code: u8,
        raw_len: usize,
        body_len: usize,
        encode_ns: i64,
    ) {
        if raw_len == 0 {
            return;
        }
        let Some(entry) = self.bucket_mut(bucket) else {
            return;
        };
        if code == CODEC_RAW {
            entry.current = CODEC_RAW;
            return;
        }
        let Some(index) = adaptive_arm_index(code) else {
            return;
        };
        let saving = ((raw_len as f64 - body_len as f64) / raw_len as f64).clamp(0.0, 1.0);
        let cpu = (encode_ns as f64 / raw_len as f64).max(0.0);
        let arm = &mut entry.arms[index];
        if arm.n == 0.0 {
            arm.n = 1.0;
            arm.saving = saving;
            arm.cpu = cpu;
        } else {
            arm.n = ADAPTIVE_DISCOUNT * arm.n + 1.0;
            arm.saving = (1.0 - ADAPTIVE_ALPHA) * arm.saving + ADAPTIVE_ALPHA * saving;
            arm.cpu = (1.0 - ADAPTIVE_ALPHA) * arm.cpu + ADAPTIVE_ALPHA * cpu;
        }
        entry.current = code;
    }

    fn bucket_mut(&mut self, name: &str) -> Option<&mut AdaptiveBucket> {
        if !self.buckets.contains_key(name) && self.buckets.len() >= ADAPTIVE_MAX_BUCKETS {
            return None;
        }
        Some(self.buckets.entry(name.to_owned()).or_default())
    }
}

fn adaptive_arm_index(code: u8) -> Option<usize> {
    match code {
        CODEC_ZSTD1 => Some(0),
        CODEC_ZSTD3 => Some(1),
        CODEC_ZSTD_HIGH => Some(2),
        _ => None,
    }
}

fn best_index(values: &[f64]) -> usize {
    let mut best = 0;
    for (index, value) in values.iter().enumerate().skip(1) {
        if *value > values[best] {
            best = index;
        }
    }
    best
}

fn minimax_code(bucket: &AdaptiveBucket) -> Option<u8> {
    let bands = [1.0f64, 0.1, 0.02];
    let arms = [
        (CODEC_RAW, 0.0, 0.0, true),
        (
            CODEC_ZSTD1,
            bucket.arms[0].saving,
            bucket.arms[0].cpu,
            bucket.arms[0].n > 0.0,
        ),
        (
            CODEC_ZSTD3,
            bucket.arms[1].saving,
            bucket.arms[1].cpu,
            bucket.arms[1].n > 0.0,
        ),
        (
            CODEC_ZSTD_HIGH,
            bucket.arms[2].saving,
            bucket.arms[2].cpu,
            bucket.arms[2].n > 0.0,
        ),
    ];
    let mut best = CODEC_RAW;
    let mut best_regret = f64::INFINITY;
    let mut found = false;
    for &(candidate_code, saving, cpu, ok) in &arms {
        if !ok {
            continue;
        }
        if candidate_code != CODEC_RAW {
            found = true;
        }
        let mut worst = 0.0f64;
        for &band in &bands {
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
            best = candidate_code;
        }
    }
    if found { Some(best) } else { None }
}
