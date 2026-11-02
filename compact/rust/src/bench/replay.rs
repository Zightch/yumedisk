use serde::{Deserialize, Serialize};

use super::corpus::SampleClass;
use super::link::LinkProfile;
use super::measure::SampleMeasurement;
use crate::policy::Profile;

/// 一条回放记录：真实网络载荷大小与上层逻辑大小分开记录。
///
/// `payload_size` 是链路上实际请求的字节数；`logical_size` 是应用以为的字节数。
/// `cache=on` 时 4 KiB 逻辑读会放大成 32 KiB 网络读，两者不一致。
#[derive(Debug, Clone)]
pub struct TraceEntry {
    pub class: SampleClass,
    pub payload_size: usize,
    pub logical_size: usize,
    pub operations: u64,
}

#[derive(Debug, Clone)]
pub struct Trace {
    pub name: &'static str,
    pub concurrency: u64,
    pub entries: Vec<TraceEntry>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct TraceReport {
    pub trace: String,
    pub profile: String,
    pub link: String,
    pub operations: u64,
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

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct ReplayReport {
    pub traces: Vec<TraceReport>,
}

/// 内置的回放场景。座子不抓真实包，场景只表达请求大小和并发。
pub fn builtin_traces() -> Vec<Trace> {
    vec![
        Trace {
            name: "random-4k-cache-off",
            concurrency: 8,
            entries: vec![TraceEntry {
                class: SampleClass::Random,
                payload_size: 4096,
                logical_size: 4096,
                operations: 20_000,
            }],
        },
        Trace {
            name: "random-4k-cache-32k",
            concurrency: 8,
            entries: vec![TraceEntry {
                class: SampleClass::Random,
                payload_size: 32 * 1024,
                logical_size: 4096,
                operations: 20_000,
            }],
        },
        Trace {
            name: "sequential-1m",
            concurrency: 4,
            entries: vec![TraceEntry {
                class: SampleClass::Counter,
                payload_size: 60 * 1024,
                logical_size: 60 * 1024,
                operations: 200,
            }],
        },
        Trace {
            name: "metadata-4k",
            concurrency: 8,
            entries: vec![TraceEntry {
                class: SampleClass::Dirent,
                payload_size: 4096,
                logical_size: 4096,
                operations: 5_000,
            }],
        },
        Trace {
            name: "mixed-fs",
            concurrency: 8,
            entries: vec![
                TraceEntry {
                    class: SampleClass::Text,
                    payload_size: 8192,
                    logical_size: 8192,
                    operations: 2_000,
                },
                TraceEntry {
                    class: SampleClass::Dirent,
                    payload_size: 4096,
                    logical_size: 4096,
                    operations: 2_000,
                },
                TraceEntry {
                    class: SampleClass::Random,
                    payload_size: 4096,
                    logical_size: 4096,
                    operations: 500,
                },
                TraceEntry {
                    class: SampleClass::Zero,
                    payload_size: 32 * 1024,
                    logical_size: 32 * 1024,
                    operations: 200,
                },
            ],
        },
    ]
}

fn find_sample<'a>(
    samples: &'a [SampleMeasurement],
    entry: &TraceEntry,
) -> Option<&'a SampleMeasurement> {
    samples.iter().find(|sample| {
        sample.sample.class == entry.class && sample.sample.size == entry.payload_size
    })
}

fn total_time_ns(
    cpu_ns: f64,
    wire_bytes: u64,
    operations: u64,
    concurrency: u64,
    link: &LinkProfile,
) -> f64 {
    let wire_ns = link.transfer_ns(wire_bytes as usize);
    let rounds = operations.div_ceil(concurrency.max(1));
    cpu_ns.max(wire_ns) + link.rtt_ns() * rounds as f64
}

/// 按策略和 oracle 分别回放所有内置场景。
pub fn run_replay(samples: &[SampleMeasurement], links: &[LinkProfile]) -> ReplayReport {
    let mut report = ReplayReport::default();
    for trace in builtin_traces() {
        for profile in Profile::ALL {
            for link in links {
                let mut operations = 0u64;
                let mut logical_bytes = 0u64;
                let mut policy_wire_bytes = 0u64;
                let mut oracle_wire_bytes = 0u64;
                let mut policy_cpu_ns = 0.0;
                let mut oracle_cpu_ns = 0.0;

                for entry in &trace.entries {
                    let Some(sample) = find_sample(samples, entry) else {
                        continue;
                    };
                    let (effective, _, _) = sample.policy_effective(profile);
                    let best = sample.oracle(link);
                    let count = entry.operations as f64;

                    operations += entry.operations;
                    logical_bytes += entry.logical_size as u64 * entry.operations;
                    policy_wire_bytes += effective.wire_bytes as u64 * entry.operations;
                    oracle_wire_bytes += best.wire_bytes as u64 * entry.operations;
                    policy_cpu_ns +=
                        (effective.encode.median_ns + effective.decode.median_ns) * count;
                    oracle_cpu_ns += (best.encode.median_ns + best.decode.median_ns) * count;
                }

                let policy_time_ns = total_time_ns(
                    policy_cpu_ns,
                    policy_wire_bytes,
                    operations,
                    trace.concurrency,
                    link,
                );
                let oracle_time_ns = total_time_ns(
                    oracle_cpu_ns,
                    oracle_wire_bytes,
                    operations,
                    trace.concurrency,
                    link,
                );
                let time_regret = if oracle_time_ns > 0.0 {
                    (policy_time_ns - oracle_time_ns) / oracle_time_ns
                } else {
                    0.0
                };
                let throughput = if policy_time_ns > 0.0 {
                    logical_bytes as f64 * 1e9 / policy_time_ns
                } else {
                    0.0
                };

                report.traces.push(TraceReport {
                    trace: trace.name.to_string(),
                    profile: profile.label().to_string(),
                    link: link.name.clone(),
                    operations,
                    logical_bytes,
                    policy_wire_bytes,
                    oracle_wire_bytes,
                    policy_cpu_ns,
                    oracle_cpu_ns,
                    policy_time_ns,
                    oracle_time_ns,
                    time_regret,
                    policy_throughput_bytes_per_sec: throughput,
                });
            }
        }
    }
    report
}
