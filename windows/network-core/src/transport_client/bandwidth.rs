//! Socket write bandwidth estimate for one connection.

const DEFAULT_GBPS: f64 = 0.1;
const BANDWIDTH_LAG: f64 = 0.1;
const BANDWIDTH_JUMP: f64 = 4.0;

#[derive(Debug, Default)]
pub(super) struct BandwidthEstimator {
    gbps: f64,
    samples: u32,
    large: u32,
}

impl BandwidthEstimator {
    pub(super) fn new() -> Self {
        Self::default()
    }

    pub(super) fn observe(&mut self, bytes: usize, busy_ns: i64) {
        if bytes < 4 * 1024 || busy_ns < 1_000 {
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
    }

    pub(super) fn gbps(&self) -> f64 {
        if self.samples == 0 {
            DEFAULT_GBPS
        } else {
            self.gbps
        }
    }
}
