use serde::{Deserialize, Serialize};

/// 一组耗时样本的汇总，单位是纳秒。
#[derive(Debug, Clone, Copy, Default, Serialize, Deserialize, PartialEq)]
pub struct Stats {
    pub median_ns: f64,
    pub p95_ns: f64,
    pub mean_ns: f64,
    pub samples: usize,
}

impl Stats {
    #[allow(clippy::manual_is_multiple_of)]
    pub fn from_samples(mut samples: Vec<f64>) -> Self {
        if samples.is_empty() {
            return Self::default();
        }
        samples.sort_by(|left, right| left.total_cmp(right));
        let count = samples.len();
        let median = if count % 2 == 0 {
            (samples[count / 2 - 1] + samples[count / 2]) / 2.0
        } else {
            samples[count / 2]
        };
        let p95_index = ((count as f64 * 0.95).ceil() as usize).saturating_sub(1);
        let p95 = samples[p95_index.min(count - 1)];
        let mean = samples.iter().sum::<f64>() / count as f64;
        Self {
            median_ns: median,
            p95_ns: p95,
            mean_ns: mean,
            samples: count,
        }
    }
}
