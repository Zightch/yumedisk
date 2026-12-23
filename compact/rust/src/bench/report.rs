//! Benchmark report schema, generation and baseline comparison.

use std::collections::BTreeMap;

mod compare;
pub use compare::compare_report;
use std::time::{SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};

use crate::CompactSession;
use crate::bench::corpus::CorpusSample;
use crate::bench::measure::{CANDIDATES, candidate_name, classify_sample, measure_sample};
use crate::bench::{Profile, select};
use crate::policy::PayloadClass;
use crate::wire::{CODEC_RAW, CODEC_SOLID_BYTE};

pub const REPORT_SCHEMA: u32 = 1;

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct HostInfo {
    pub os: String,
    pub arch: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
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

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct Stats {
    pub median_ns: f64,
    pub p95_ns: f64,
    pub mean_ns: f64,
    pub samples: usize,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct CandidateReport {
    pub candidate: String,
    pub code: u8,
    pub representable: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub wire_bytes: Option<usize>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub ratio: Option<f64>,
    pub meets_floor: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub encode_ns: Option<Stats>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub decode_ns: Option<Stats>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub break_even_bps: Option<f64>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SampleReport {
    pub class: String,
    pub size: usize,
    pub candidates: Vec<CandidateReport>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SelectionCount {
    pub codec: String,
    pub count: usize,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct PolicyReport {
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

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ReplayTrace {
    pub trace: String,
    pub profile: String,
    pub link: String,
    pub operations: usize,
    pub logical_bytes: u64,
    pub policy_wire_bytes: u64,
    pub oracle_wire_bytes: u64,
    pub policy_cpu_ns: f64,
    pub oracle_cpu_ns: f64,
    pub policy_time_ns: f64,
    pub oracle_time_ns: f64,
    pub time_regret: f64,
    pub policy_throughput_bytes_per_sec: f64,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ReplayReport {
    pub traces: Vec<ReplayTrace>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct Report {
    pub schema: u32,
    pub generated_unix: u64,
    pub host: HostInfo,
    pub config: BenchConfig,
    pub samples: Vec<SampleReport>,
    pub policy: Vec<PolicyReport>,
    pub replay: ReplayReport,
}

#[derive(Debug, Clone, Copy)]
pub struct LinkProfile {
    pub name: &'static str,
    pub bandwidth_bps: f64,
    pub rtt_ns: f64,
}

pub const LINKS: [LinkProfile; 4] = [
    LinkProfile {
        name: "lan",
        bandwidth_bps: 1e9,
        rtt_ns: 200_000.0,
    },
    LinkProfile {
        name: "broadband",
        bandwidth_bps: 100e6,
        rtt_ns: 20_000_000.0,
    },
    LinkProfile {
        name: "mobile",
        bandwidth_bps: 20e6,
        rtt_ns: 50_000_000.0,
    },
    LinkProfile {
        name: "poor",
        bandwidth_bps: 5e6,
        rtt_ns: 120_000_000.0,
    },
];

pub fn parse_links(value: Option<&str>) -> Result<Vec<LinkProfile>, String> {
    let Some(value) = value else {
        return Ok(LINKS.to_vec());
    };
    let mut links = Vec::new();
    for name in value
        .split(',')
        .map(str::trim)
        .filter(|name| !name.is_empty())
    {
        let Some(link) = LINKS.iter().find(|link| link.name == name) else {
            return Err(format!("unknown link {name}"));
        };
        links.push(*link);
    }
    if links.is_empty() {
        return Err("no links selected".to_owned());
    }
    Ok(links)
}

pub fn generate_report(
    samples: &[CorpusSample],
    config: &BenchConfig,
    links: &[LinkProfile],
) -> Report {
    let session = CompactSession::new(false, true);
    let sample_reports: Vec<SampleReport> = samples
        .iter()
        .map(|sample| measure_sample(&session, sample, config.warmup, config.iters, config.runs))
        .collect();

    // Keep classification paired with the measured instance, even when
    // different corpus samples share a label and size.
    let measured: Vec<_> = samples
        .iter()
        .zip(&sample_reports)
        .map(|(sample, report)| MeasuredSample {
            report,
            class: classify_sample(&sample.data),
        })
        .collect();
    let policy = build_policy(&measured, links);
    let replay = crate::bench::replay::build_replay(&measured, links);

    Report {
        schema: REPORT_SCHEMA,
        generated_unix: SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|duration| duration.as_secs())
            .unwrap_or(0),
        host: HostInfo {
            os: std::env::consts::OS.to_owned(),
            arch: std::env::consts::ARCH.to_owned(),
        },
        config: config.clone(),
        samples: sample_reports,
        policy,
        replay,
    }
}

#[derive(Debug, Clone, Copy)]
pub(super) struct ResolvedPolicy {
    pub code: u8,
    pub wire_bytes: usize,
    pub cpu_ns: f64,
    pub fallback: bool,
}

#[derive(Clone, Copy)]
pub(super) struct MeasuredSample<'a> {
    pub report: &'a SampleReport,
    pub class: PayloadClass,
}

impl MeasuredSample<'_> {
    pub(super) fn resolve(self, profile: Profile) -> ResolvedPolicy {
        let selected = select(self.class, self.report.size, profile);
        let candidate = |code| {
            self.report
                .candidates
                .iter()
                .find(|item| item.code == code && item.representable)
        };
        if selected != CODEC_RAW
            && let Some(report) = candidate(selected)
            && (selected == CODEC_SOLID_BYTE || report.meets_floor)
            && let Some(wire_bytes) = report.wire_bytes
        {
            return ResolvedPolicy {
                code: selected,
                wire_bytes,
                cpu_ns: candidate_cpu_ns(report),
                fallback: false,
            };
        }
        ResolvedPolicy {
            code: CODEC_RAW,
            wire_bytes: self.report.size,
            cpu_ns: candidate(CODEC_RAW).map_or(0.0, candidate_cpu_ns),
            fallback: selected != CODEC_RAW,
        }
    }
}

fn candidate_cpu_ns(report: &CandidateReport) -> f64 {
    report
        .encode_ns
        .as_ref()
        .map_or(0.0, |stats| stats.median_ns)
        + report
            .decode_ns
            .as_ref()
            .map_or(0.0, |stats| stats.median_ns)
}

pub(super) fn oracle_resolution(sample: &SampleReport, link: &LinkProfile) -> (usize, f64, f64) {
    // The oracle wire choice uses a deterministic cost estimate so byte
    // regret is stable across runs and machines. The reported CPU/time cost
    // still uses the measured medians of the chosen candidate.
    let mut best_candidate: Option<&CandidateReport> = None;
    let mut best_estimated_cost = f64::INFINITY;
    for candidate in &sample.candidates {
        if !candidate.representable {
            continue;
        }
        let Some(wire) = candidate.wire_bytes else {
            continue;
        };
        let estimated_cost = estimated_oracle_cpu_ns(candidate.code, sample.size)
            + wire as f64 * 8.0 / link.bandwidth_bps * 1e9;
        if estimated_cost < best_estimated_cost {
            best_estimated_cost = estimated_cost;
            best_candidate = Some(candidate);
        }
    }
    let Some(candidate) = best_candidate else {
        let wire = sample.size;
        let cpu = 0.0;
        return (
            wire,
            cpu,
            cpu + wire as f64 * 8.0 / link.bandwidth_bps * 1e9 + link.rtt_ns,
        );
    };
    let wire = candidate.wire_bytes.unwrap_or(sample.size);
    let cpu = candidate_cpu_ns(candidate);
    let cost = cpu + wire as f64 * 8.0 / link.bandwidth_bps * 1e9 + link.rtt_ns;
    (wire, cpu, cost)
}

fn estimated_oracle_cpu_ns(code: u8, raw_len: usize) -> f64 {
    let bytes = raw_len as f64;
    match code {
        CODEC_RAW | CODEC_SOLID_BYTE => 0.2 * bytes,
        crate::wire::CODEC_ZSTD1 => 5_000.0 + 2.0 * bytes,
        crate::wire::CODEC_ZSTD3 => 6_000.0 + 2.5 * bytes,
        crate::wire::CODEC_ZSTD_HIGH => 10_000.0 + 10.0 * bytes,
        _ => 5_000.0 + 5.0 * bytes,
    }
}

fn build_policy(samples: &[MeasuredSample<'_>], links: &[LinkProfile]) -> Vec<PolicyReport> {
    let mut policy_reports = Vec::new();
    for profile in Profile::ALL {
        for link in links {
            let mut logical_bytes = 0u64;
            let mut policy_wire_bytes = 0u64;
            let mut oracle_wire_bytes = 0u64;
            let mut policy_cpu_ns = 0.0f64;
            let mut oracle_cpu_ns = 0.0f64;
            let mut policy_cost_ns = 0.0f64;
            let mut oracle_cost_ns = 0.0f64;
            let mut fallbacks = 0usize;
            let mut selections: BTreeMap<&'static str, usize> = BTreeMap::new();

            for sample in samples {
                let report = sample.report;
                logical_bytes += report.size as u64;
                let resolved = sample.resolve(profile);
                if resolved.fallback {
                    fallbacks += 1;
                }
                *selections.entry(candidate_name(resolved.code)).or_insert(0) += 1;
                policy_wire_bytes += resolved.wire_bytes as u64;
                policy_cpu_ns += resolved.cpu_ns;
                policy_cost_ns += resolved.cpu_ns
                    + resolved.wire_bytes as f64 * 8.0 / link.bandwidth_bps * 1e9
                    + link.rtt_ns;

                let (oracle_wire, oracle_cpu, oracle_cost) = oracle_resolution(report, link);
                oracle_wire_bytes += oracle_wire as u64;
                oracle_cpu_ns += oracle_cpu;
                oracle_cost_ns += oracle_cost;
            }

            let logical = logical_bytes.max(1) as f64;
            let selection_counts = selections
                .into_iter()
                .map(|(codec, count)| SelectionCount {
                    codec: codec.to_owned(),
                    count,
                })
                .collect();
            policy_reports.push(PolicyReport {
                profile: profile.label().to_owned(),
                link: link.name.to_owned(),
                samples: samples.len(),
                logical_bytes,
                policy_wire_bytes,
                oracle_wire_bytes,
                policy_cpu_ns,
                oracle_cpu_ns,
                policy_cost_ns,
                oracle_cost_ns,
                policy_ratio: policy_wire_bytes as f64 / logical,
                oracle_ratio: oracle_wire_bytes as f64 / logical,
                byte_regret: if oracle_wire_bytes > 0 {
                    (policy_wire_bytes as f64 - oracle_wire_bytes as f64) / oracle_wire_bytes as f64
                } else {
                    0.0
                },
                time_regret: if oracle_cost_ns > 0.0 {
                    (policy_cost_ns - oracle_cost_ns) / oracle_cost_ns
                } else {
                    0.0
                },
                fallbacks,
                selections: selection_counts,
            });
        }
    }
    policy_reports
}

pub fn candidate_codes() -> impl Iterator<Item = u8> {
    CANDIDATES.iter().map(|candidate| candidate.code)
}

pub fn candidate_count() -> usize {
    candidate_codes().count()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn lost_candidate_is_a_regression_even_without_wire_size() {
        let sample = CorpusSample {
            class: "solid".into(),
            size: 128,
            data: vec![1; 128],
        };
        let baseline = generate_report(
            &[sample],
            &BenchConfig {
                warmup: 0,
                iters: 1,
                runs: 1,
            },
            &[],
        );
        let mut current = baseline.clone();
        let candidate = &mut current.samples[0].candidates[0];
        candidate.representable = false;
        candidate.wire_bytes = None;
        assert_eq!(
            compare_report(&current, &baseline, 0.0, false)
                .unwrap()
                .len(),
            1
        );
    }

    #[test]
    fn duplicate_labels_do_not_overwrite_sample_classification() {
        let samples = [vec![7; 128], (0..128).collect()].map(|data| CorpusSample {
            class: "mixed".to_owned(),
            size: data.len(),
            data,
        });
        let report = generate_report(
            &samples,
            &BenchConfig {
                warmup: 0,
                iters: 1,
                runs: 1,
            },
            &LINKS[..1],
        );
        assert!(
            compare_report(&report, &report, 0.0, true)
                .unwrap()
                .is_empty()
        );
        for row in report.policy {
            assert_eq!(row.policy_wire_bytes, 129);
            assert_eq!(row.fallbacks, 0);
        }
    }
}
