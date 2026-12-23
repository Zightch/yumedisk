//! Candidate timing for the benchmark matrix.

use std::time::Instant;

use crate::CompactSession;
use crate::bench::corpus::CorpusSample;
use crate::bench::report::{CandidateReport, SampleReport, Stats};
use crate::bench::tools::decode_code as bench_decode_code;
use crate::bench::tools::encode_code as bench_encode_code;
use crate::policy::classify;
use crate::wire::{
    CODEC_RAW, CODEC_SOLID_BYTE, CODEC_ZSTD_HIGH, CODEC_ZSTD1, CODEC_ZSTD3, codec_label,
    meets_savings_floor,
};

#[derive(Debug, Clone, Copy)]
pub struct Candidate {
    pub name: &'static str,
    pub code: u8,
}

pub const CANDIDATES: [Candidate; 5] = [
    Candidate {
        name: codec_label(CODEC_RAW),
        code: CODEC_RAW,
    },
    Candidate {
        name: codec_label(CODEC_ZSTD1),
        code: CODEC_ZSTD1,
    },
    Candidate {
        name: codec_label(CODEC_ZSTD3),
        code: CODEC_ZSTD3,
    },
    Candidate {
        name: codec_label(CODEC_ZSTD_HIGH),
        code: CODEC_ZSTD_HIGH,
    },
    Candidate {
        name: codec_label(CODEC_SOLID_BYTE),
        code: CODEC_SOLID_BYTE,
    },
];

pub fn candidate_name(code: u8) -> &'static str {
    let label = codec_label(code);
    if label.is_empty() { "unknown" } else { label }
}

pub fn summarize(mut values: Vec<f64>) -> Stats {
    if values.is_empty() {
        return Stats::default();
    }
    values.sort_by(|left, right| left.total_cmp(right));
    let count = values.len();
    let median = if count % 2 == 0 {
        (values[count / 2 - 1] + values[count / 2]) / 2.0
    } else {
        values[count / 2]
    };
    let p95_index = count - 1 - count / 20;
    let sum: f64 = values.iter().sum();
    Stats {
        median_ns: median,
        p95_ns: values[p95_index],
        mean_ns: sum / count as f64,
        samples: count,
    }
}

fn batch_size(len: usize) -> usize {
    if len < 4096 { 16 } else { 1 }
}

pub fn measure_sample(
    session: &CompactSession,
    sample: &CorpusSample,
    warmup: usize,
    iters: usize,
    runs: usize,
) -> SampleReport {
    let mut candidates = Vec::with_capacity(CANDIDATES.len());
    for candidate in CANDIDATES {
        candidates.push(measure_candidate(
            session,
            candidate,
            &sample.data,
            warmup,
            iters,
            runs,
        ));
    }
    SampleReport {
        class: sample.class.clone(),
        size: sample.size,
        candidates,
    }
}

fn measure_candidate(
    session: &CompactSession,
    candidate: Candidate,
    data: &[u8],
    warmup: usize,
    iters: usize,
    runs: usize,
) -> CandidateReport {
    let Ok(body) = bench_encode_code(session, candidate.code, data) else {
        return unrepresentable(candidate);
    };

    for _ in 0..warmup {
        if bench_encode_code(session, candidate.code, data).is_err() {
            return unrepresentable(candidate);
        }
    }

    let batch = batch_size(data.len());
    let Some(encode_samples) = time_operations(runs, iters, batch, || {
        bench_encode_code(session, candidate.code, data)
    }) else {
        return unrepresentable(candidate);
    };

    for _ in 0..warmup {
        if bench_decode_code(session, candidate.code, &body, data.len()).is_err() {
            return unrepresentable(candidate);
        }
    }
    let Some(decode_samples) = time_operations(runs, iters, batch, || {
        bench_decode_code(session, candidate.code, &body, data.len())
    }) else {
        return unrepresentable(candidate);
    };

    let encode_stats = summarize(encode_samples);
    let decode_stats = summarize(decode_samples);
    let wire_bytes = body.len();
    let ratio = wire_bytes as f64 / data.len() as f64;
    let meets_floor = matches!(candidate.code, CODEC_RAW | CODEC_SOLID_BYTE)
        || meets_savings_floor(data.len(), wire_bytes);
    let break_even_bps =
        if !matches!(candidate.code, CODEC_RAW | CODEC_SOLID_BYTE) && data.len() > wire_bytes {
            let total_ns = encode_stats.median_ns + decode_stats.median_ns;
            if total_ns > 0.0 {
                Some((data.len() - wire_bytes) as f64 * 8.0 * 1e9 / total_ns)
            } else {
                None
            }
        } else {
            None
        };

    CandidateReport {
        candidate: candidate.name.to_owned(),
        code: candidate.code,
        representable: true,
        wire_bytes: Some(wire_bytes),
        ratio: Some(ratio),
        meets_floor,
        encode_ns: Some(encode_stats),
        decode_ns: Some(decode_stats),
        break_even_bps,
    }
}

fn time_operations(
    runs: usize,
    iters: usize,
    batch: usize,
    mut operation: impl FnMut() -> crate::Result<Vec<u8>>,
) -> Option<Vec<f64>> {
    let mut samples = Vec::with_capacity(runs * iters);
    for _ in 0..runs {
        for _ in 0..iters {
            let start = Instant::now();
            for _ in 0..batch {
                if operation().is_err() {
                    return None;
                }
            }
            let elapsed = start.elapsed().as_nanos() as f64;
            samples.push(elapsed / batch as f64);
        }
    }
    Some(samples)
}

fn unrepresentable(candidate: Candidate) -> CandidateReport {
    CandidateReport {
        candidate: candidate.name.to_owned(),
        code: candidate.code,
        representable: false,
        wire_bytes: None,
        ratio: None,
        meets_floor: false,
        encode_ns: None,
        decode_ns: None,
        break_even_bps: None,
    }
}

pub fn classify_sample(data: &[u8]) -> crate::policy::PayloadClass {
    classify(data)
}
