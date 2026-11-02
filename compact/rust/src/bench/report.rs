use std::collections::BTreeMap;
use std::time::{SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};

use super::link::LinkProfile;
use super::measure::{SampleMeasurement, candidate_break_even};
use super::replay::ReplayReport;
use super::stats::Stats;
use crate::policy::Profile;

pub const REPORT_SCHEMA: u32 = 1;

/// 低于这个耗时的候选不参与基线比较，避免把计时噪声当成回退。
const MIN_TIMING_COMPARISON_NS: f64 = 2_000.0;

/// 座子配置。语料固定，长度和类别不随运行变化。
#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct BenchConfig {
    pub warmup: usize,
    pub iters: usize,
    pub runs: usize,
}

impl Default for BenchConfig {
    fn default() -> Self {
        Self {
            warmup: 3,
            iters: 10,
            runs: 3,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct HostInfo {
    pub os: String,
    pub arch: String,
}

impl HostInfo {
    pub fn current() -> Self {
        Self {
            os: std::env::consts::OS.to_string(),
            arch: std::env::consts::ARCH.to_string(),
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct CandidateResult {
    pub candidate: String,
    pub code: u8,
    pub representable: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub wire_bytes: Option<usize>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub ratio: Option<f64>,
    #[serde(default)]
    pub meets_floor: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub encode_ns: Option<Stats>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub decode_ns: Option<Stats>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub break_even_bps: Option<f64>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SampleReport {
    pub class: String,
    pub size: usize,
    pub candidates: Vec<CandidateResult>,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct SelectionCount {
    pub codec: String,
    pub count: usize,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct PolicySummary {
    pub profile: String,
    pub link: String,
    pub samples: usize,
    pub logical_bytes: u64,
    pub policy_wire_bytes: u64,
    pub oracle_wire_bytes: u64,
    pub policy_cpu_ns: f64,
    pub oracle_cpu_ns: f64,
    pub policy_cost_ns: f64,
    pub oracle_cost_ns: f64,
    pub policy_ratio: f64,
    pub oracle_ratio: f64,
    pub byte_regret: f64,
    pub time_regret: f64,
    pub fallbacks: usize,
    pub selections: Vec<SelectionCount>,
}

impl PolicySummary {
    pub fn empty(profile: Profile, link: &LinkProfile) -> Self {
        Self {
            profile: profile.label().to_string(),
            link: link.name.clone(),
            samples: 0,
            logical_bytes: 0,
            policy_wire_bytes: 0,
            oracle_wire_bytes: 0,
            policy_cpu_ns: 0.0,
            oracle_cpu_ns: 0.0,
            policy_cost_ns: 0.0,
            oracle_cost_ns: 0.0,
            policy_ratio: 0.0,
            oracle_ratio: 0.0,
            byte_regret: 0.0,
            time_regret: 0.0,
            fallbacks: 0,
            selections: Vec::new(),
        }
    }

    pub fn finish(&mut self) {
        if self.logical_bytes > 0 {
            self.policy_ratio = self.policy_wire_bytes as f64 / self.logical_bytes as f64;
            self.oracle_ratio = self.oracle_wire_bytes as f64 / self.logical_bytes as f64;
        }
        self.byte_regret =
            relative_gap(self.policy_wire_bytes as f64, self.oracle_wire_bytes as f64);
        self.time_regret = relative_gap(self.policy_cost_ns, self.oracle_cost_ns);
    }
}

fn relative_gap(current: f64, reference: f64) -> f64 {
    if reference <= 0.0 {
        return 0.0;
    }
    (current - reference) / reference
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct BenchReport {
    pub schema: u32,
    pub generated_unix: u64,
    pub host: HostInfo,
    pub config: BenchConfig,
    pub samples: Vec<SampleReport>,
    pub policy: Vec<PolicySummary>,
    pub replay: ReplayReport,
}

pub fn build_report(
    config: BenchConfig,
    measurements: &[SampleMeasurement],
    policy: Vec<PolicySummary>,
    replay: ReplayReport,
) -> BenchReport {
    let samples = measurements
        .iter()
        .map(|measurement| SampleReport {
            class: measurement.sample.class.label().to_string(),
            size: measurement.sample.size,
            candidates: measurement
                .candidates
                .iter()
                .map(|candidate| CandidateResult {
                    candidate: candidate.candidate.label().to_string(),
                    code: candidate.candidate.code(),
                    representable: candidate.representable,
                    wire_bytes: candidate.representable.then_some(candidate.wire_bytes),
                    ratio: candidate
                        .representable
                        .then(|| candidate.wire_bytes as f64 / measurement.sample.size as f64),
                    meets_floor: candidate.meets_floor,
                    encode_ns: candidate.representable.then_some(candidate.encode),
                    decode_ns: candidate.representable.then_some(candidate.decode),
                    break_even_bps: candidate_break_even(measurement.sample.size, candidate),
                })
                .collect(),
        })
        .collect();

    BenchReport {
        schema: REPORT_SCHEMA,
        generated_unix: SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|duration| duration.as_secs())
            .unwrap_or(0),
        host: HostInfo::current(),
        config,
        samples,
        policy,
        replay,
    }
}

/// 相对基线的一次指标回退。
#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct Regression {
    pub sample: String,
    pub candidate: String,
    pub metric: String,
    pub baseline: f64,
    pub current: f64,
    pub change: f64,
}

fn sample_key(sample: &SampleReport) -> String {
    format!("{}-{}", sample.class, sample.size)
}

fn candidate_map(sample: &SampleReport) -> BTreeMap<&str, &CandidateResult> {
    sample
        .candidates
        .iter()
        .map(|candidate| (candidate.candidate.as_str(), candidate))
        .collect()
}

fn check_metric(
    regressions: &mut Vec<Regression>,
    sample: &str,
    candidate: &str,
    metric: &str,
    baseline: f64,
    current: f64,
    tolerance: f64,
) {
    let change = if baseline == 0.0 {
        if current > 0.0 { 1.0 } else { 0.0 }
    } else {
        (current - baseline) / baseline
    };
    if change > tolerance {
        regressions.push(Regression {
            sample: sample.to_string(),
            candidate: candidate.to_string(),
            metric: metric.to_string(),
            baseline,
            current,
            change,
        });
    }
}

/// 比较两份报告。
///
/// 默认只比较 wire 字节和策略字节后悔值，这两项只由压缩结果决定，跨运行稳定。
/// `compare_timing` 打开后才比较编码、解码耗时和策略时间后悔值。
pub fn compare_reports(
    current: &BenchReport,
    baseline: &BenchReport,
    tolerance: f64,
    compare_timing: bool,
) -> Vec<Regression> {
    let mut regressions = Vec::new();
    if current.schema != baseline.schema {
        regressions.push(Regression {
            sample: "report".into(),
            candidate: "-".into(),
            metric: "schema".into(),
            baseline: baseline.schema as f64,
            current: current.schema as f64,
            change: 1.0,
        });
        return regressions;
    }

    let current_samples: BTreeMap<String, &SampleReport> = current
        .samples
        .iter()
        .map(|sample| (sample_key(sample), sample))
        .collect();
    for baseline_sample in &baseline.samples {
        let key = sample_key(baseline_sample);
        let Some(current_sample) = current_samples.get(&key) else {
            continue;
        };
        let current_candidates = candidate_map(current_sample);
        for baseline_candidate in &baseline_sample.candidates {
            let Some(current_candidate) =
                current_candidates.get(baseline_candidate.candidate.as_str())
            else {
                continue;
            };
            if let (Some(base), Some(now)) =
                (baseline_candidate.wire_bytes, current_candidate.wire_bytes)
            {
                check_metric(
                    &mut regressions,
                    &key,
                    &baseline_candidate.candidate,
                    "wire_bytes",
                    base as f64,
                    now as f64,
                    tolerance,
                );
            }
            if compare_timing {
                if let (Some(base), Some(now)) =
                    (baseline_candidate.encode_ns, current_candidate.encode_ns)
                {
                    if base.median_ns >= MIN_TIMING_COMPARISON_NS {
                        check_metric(
                            &mut regressions,
                            &key,
                            &baseline_candidate.candidate,
                            "encode_median_ns",
                            base.median_ns,
                            now.median_ns,
                            tolerance,
                        );
                    }
                }
                if let (Some(base), Some(now)) =
                    (baseline_candidate.decode_ns, current_candidate.decode_ns)
                {
                    if base.median_ns >= MIN_TIMING_COMPARISON_NS {
                        check_metric(
                            &mut regressions,
                            &key,
                            &baseline_candidate.candidate,
                            "decode_median_ns",
                            base.median_ns,
                            now.median_ns,
                            tolerance,
                        );
                    }
                }
            }
        }
    }

    let current_policy: BTreeMap<(String, String), &PolicySummary> = current
        .policy
        .iter()
        .map(|summary| ((summary.profile.clone(), summary.link.clone()), summary))
        .collect();
    for baseline_summary in &baseline.policy {
        let key = (
            baseline_summary.profile.clone(),
            baseline_summary.link.clone(),
        );
        let Some(current_summary) = current_policy.get(&key) else {
            continue;
        };
        let label = format!("{}/{}", baseline_summary.profile, baseline_summary.link);
        if compare_timing {
            check_metric(
                &mut regressions,
                &label,
                "policy",
                "time_regret",
                baseline_summary.time_regret,
                current_summary.time_regret,
                tolerance,
            );
        }
        check_metric(
            &mut regressions,
            &label,
            "policy",
            "byte_regret",
            baseline_summary.byte_regret,
            current_summary.byte_regret,
            tolerance,
        );
    }

    regressions
}
