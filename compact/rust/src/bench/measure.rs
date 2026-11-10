use std::hint::black_box;
use std::time::Instant;

use crate::codec::{Codec, CodecContext, Encoded};
use crate::error::CompactError;
use crate::policy::{Profile, select_for};
use crate::wire::{MAX_RAW_BYTES, meets_savings_floor};

use super::corpus::Sample;
use super::link::{LinkProfile, break_even_bps};
use super::report::{BenchConfig, PolicySummary, SelectionCount};
use super::stats::Stats;

/// 基准座子测量的候选压缩方式。chunked-flate 按块大小分成两个候选。
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Candidate {
    Raw,
    Zstd1,
    Zstd3,
    ZstdHigh,
    Chunked4K,
    Chunked8K,
    DeltaU32Zstd1,
    Shuffle16Zstd1,
    SolidByte,
}

impl Candidate {
    pub const ALL: [Candidate; 9] = [
        Candidate::Raw,
        Candidate::Zstd1,
        Candidate::Zstd3,
        Candidate::ZstdHigh,
        Candidate::Chunked4K,
        Candidate::Chunked8K,
        Candidate::DeltaU32Zstd1,
        Candidate::Shuffle16Zstd1,
        Candidate::SolidByte,
    ];

    pub fn label(self) -> &'static str {
        match self {
            Self::Raw => "raw",
            Self::Zstd1 => "zstd-1",
            Self::Zstd3 => "zstd-3",
            Self::ZstdHigh => "zstd-high",
            Self::Chunked4K => "chunked-flate-4k",
            Self::Chunked8K => "chunked-flate-8k",
            Self::DeltaU32Zstd1 => "delta-u32+zstd-1",
            Self::Shuffle16Zstd1 => "shuffle16+zstd-1",
            Self::SolidByte => "solid-byte",
        }
    }

    pub fn code(self) -> u8 {
        match self {
            Self::Raw => Codec::Raw.code(),
            Self::Zstd1 => Codec::Zstd1.code(),
            Self::Zstd3 => Codec::Zstd3.code(),
            Self::ZstdHigh => Codec::ZstdHigh.code(),
            Self::Chunked4K | Self::Chunked8K => Codec::ChunkedFlate.code(),
            Self::DeltaU32Zstd1 => Codec::DeltaU32Zstd1.code(),
            Self::Shuffle16Zstd1 => Codec::Shuffle16Zstd1.code(),
            Self::SolidByte => Codec::SolidByte.code(),
        }
    }

    pub fn from_codec(codec: Codec) -> Self {
        match codec {
            Codec::Raw => Self::Raw,
            Codec::Zstd1 => Self::Zstd1,
            Codec::Zstd3 => Self::Zstd3,
            Codec::ZstdHigh => Self::ZstdHigh,
            Codec::ChunkedFlate => Self::Chunked8K,
            Codec::DeltaU32Zstd1 => Self::DeltaU32Zstd1,
            Codec::Shuffle16Zstd1 => Self::Shuffle16Zstd1,
            Codec::SolidByte => Self::SolidByte,
        }
    }

    pub fn is_special(self) -> bool {
        matches!(self, Self::Raw | Self::SolidByte)
    }

    pub fn encode(self, context: &mut CodecContext, input: &[u8]) -> Result<Encoded, CompactError> {
        match self {
            Self::Raw => context.encode(Codec::Raw, input),
            Self::Zstd1 => context.encode(Codec::Zstd1, input),
            Self::Zstd3 => context.encode(Codec::Zstd3, input),
            Self::ZstdHigh => context.encode(Codec::ZstdHigh, input),
            Self::Chunked4K => context.encode_chunked(input, 4 * 1024),
            Self::Chunked8K => context.encode_chunked(input, 8 * 1024),
            Self::DeltaU32Zstd1 => context.encode(Codec::DeltaU32Zstd1, input),
            Self::Shuffle16Zstd1 => context.encode(Codec::Shuffle16Zstd1, input),
            Self::SolidByte => context.encode(Codec::SolidByte, input),
        }
    }
}

/// 单个候选的测量结果。
pub struct CandidateMeasurement {
    pub candidate: Candidate,
    pub representable: bool,
    pub wire_bytes: usize,
    pub meets_floor: bool,
    pub encode: Stats,
    pub decode: Stats,
}

impl CandidateMeasurement {
    fn unavailable(candidate: Candidate) -> Self {
        Self {
            candidate,
            representable: false,
            wire_bytes: 0,
            meets_floor: false,
            encode: Stats::default(),
            decode: Stats::default(),
        }
    }

    pub fn cost_ns(&self, link: &LinkProfile) -> f64 {
        link.request_ns(
            self.encode.median_ns,
            self.decode.median_ns,
            self.wire_bytes,
        )
    }
}

/// 一条语料及其全部候选结果。
pub struct SampleMeasurement {
    pub sample: Sample,
    pub candidates: Vec<CandidateMeasurement>,
}

impl SampleMeasurement {
    fn candidate(&self, candidate: Candidate) -> Option<&CandidateMeasurement> {
        self.candidates
            .iter()
            .find(|result| result.candidate == candidate)
    }

    fn raw(&self) -> &CandidateMeasurement {
        self.candidate(Candidate::Raw)
            .expect("raw candidate is always measured")
    }

    /// 策略实际发出去的结果：压缩没有达到收益阈值时回退到 raw。
    fn effective(&self, selected: Candidate) -> (&CandidateMeasurement, bool) {
        let Some(result) = self.candidate(selected) else {
            return (self.raw(), true);
        };
        if !result.representable {
            return (self.raw(), true);
        }
        if selected.is_special() || result.meets_floor {
            (result, false)
        } else {
            (self.raw(), true)
        }
    }

    /// 返回实际发出的候选、策略选择的候选、以及是否回退到 raw。
    pub(crate) fn policy_effective(
        &self,
        profile: Profile,
    ) -> (&CandidateMeasurement, Candidate, bool) {
        let selected = Candidate::from_codec(select_for(&self.sample.data, profile));
        let (effective, fallback) = self.effective(selected);
        (effective, selected, fallback)
    }

    pub(crate) fn oracle(&self, link: &LinkProfile) -> &CandidateMeasurement {
        oracle(self, link)
    }
}

fn batch_size(len: usize) -> usize {
    if len < 4096 { 16 } else { 1 }
}

fn measure_candidate(
    context: &mut CodecContext,
    candidate: Candidate,
    data: &[u8],
    config: &BenchConfig,
) -> CandidateMeasurement {
    let mut encoded = match candidate.encode(context, data) {
        Ok(encoded) => encoded,
        Err(_) => return CandidateMeasurement::unavailable(candidate),
    };
    if encoded.body.len() > MAX_RAW_BYTES {
        return CandidateMeasurement::unavailable(candidate);
    }

    for _ in 0..config.warmup {
        match candidate.encode(context, data) {
            Ok(value) => {
                black_box(&value);
                encoded = value;
            }
            Err(_) => return CandidateMeasurement::unavailable(candidate),
        }
    }

    let batch = batch_size(data.len());
    let mut encode_samples = Vec::with_capacity(config.runs * config.iters);
    for _ in 0..config.runs {
        for _ in 0..config.iters {
            let start = Instant::now();
            for _ in 0..batch {
                match candidate.encode(context, data) {
                    Ok(value) => {
                        black_box(&value);
                    }
                    Err(_) => return CandidateMeasurement::unavailable(candidate),
                }
            }
            encode_samples.push(start.elapsed().as_nanos() as f64 / batch as f64);
        }
    }

    for _ in 0..config.warmup {
        match context.decode(encoded.code, &encoded.body, data.len()) {
            Ok(value) => {
                black_box(&value);
            }
            Err(_) => return CandidateMeasurement::unavailable(candidate),
        }
    }

    let mut decode_samples = Vec::with_capacity(config.runs * config.iters);
    for _ in 0..config.runs {
        for _ in 0..config.iters {
            let start = Instant::now();
            for _ in 0..batch {
                match context.decode(encoded.code, &encoded.body, data.len()) {
                    Ok(value) => {
                        black_box(&value);
                    }
                    Err(_) => return CandidateMeasurement::unavailable(candidate),
                }
            }
            decode_samples.push(start.elapsed().as_nanos() as f64 / batch as f64);
        }
    }

    let meets_floor = if candidate.is_special() {
        true
    } else {
        meets_savings_floor(data.len(), encoded.body.len())
    };

    CandidateMeasurement {
        candidate,
        representable: true,
        wire_bytes: encoded.body.len(),
        meets_floor,
        encode: Stats::from_samples(encode_samples),
        decode: Stats::from_samples(decode_samples),
    }
}

/// 跑完整的候选矩阵。
pub fn run_matrix(samples: &[Sample], config: &BenchConfig) -> Vec<SampleMeasurement> {
    let mut context = CodecContext::new().expect("codec context");
    let mut measurements = Vec::with_capacity(samples.len());
    for sample in samples {
        let candidates = Candidate::ALL
            .iter()
            .map(|candidate| measure_candidate(&mut context, *candidate, &sample.data, config))
            .collect();
        measurements.push(SampleMeasurement {
            sample: sample.clone(),
            candidates,
        });
    }
    measurements
}

fn oracle<'a>(sample: &'a SampleMeasurement, link: &LinkProfile) -> &'a CandidateMeasurement {
    sample
        .candidates
        .iter()
        .filter(|candidate| candidate.representable)
        .min_by(|left, right| left.cost_ns(link).total_cmp(&right.cost_ns(link)))
        .unwrap_or_else(|| sample.raw())
}

/// 计算每个档位、每条链路上的策略结果与 oracle 的差距。
pub fn summarize_policy(
    samples: &[SampleMeasurement],
    links: &[LinkProfile],
) -> Vec<PolicySummary> {
    let mut summaries = Vec::new();
    for profile in Profile::ALL {
        for link in links {
            let mut summary = PolicySummary::empty(profile, link);
            let mut selections: std::collections::BTreeMap<&'static str, usize> =
                std::collections::BTreeMap::new();

            for sample in samples {
                let selected = Candidate::from_codec(select_for(&sample.sample.data, profile));
                let (effective, fallback) = sample.effective(selected);
                let best = oracle(sample, link);

                summary.samples += 1;
                summary.logical_bytes += sample.sample.size as u64;
                summary.policy_wire_bytes += effective.wire_bytes as u64;
                summary.oracle_wire_bytes += best.wire_bytes as u64;
                summary.policy_cpu_ns += effective.encode.median_ns + effective.decode.median_ns;
                summary.oracle_cpu_ns += best.encode.median_ns + best.decode.median_ns;
                summary.policy_cost_ns += effective.cost_ns(link);
                summary.oracle_cost_ns += best.cost_ns(link);
                if fallback {
                    summary.fallbacks += 1;
                }
                *selections.entry(effective.candidate.label()).or_insert(0) += 1;
            }

            summary.selections = selections
                .into_iter()
                .map(|(codec, count)| SelectionCount {
                    codec: codec.to_string(),
                    count,
                })
                .collect();
            summary.finish();
            summaries.push(summary);
        }
    }
    summaries
}

/// 把候选测量结果折算成报告行。
pub fn candidate_break_even(raw_len: usize, candidate: &CandidateMeasurement) -> Option<f64> {
    if !candidate.representable || candidate.is_special() {
        return None;
    }
    break_even_bps(
        raw_len,
        candidate.wire_bytes,
        candidate.encode.median_ns,
        candidate.decode.median_ns,
    )
}

impl CandidateMeasurement {
    pub fn is_special(&self) -> bool {
        self.candidate.is_special()
    }
}
