//! Replay time model over built-in workload traces.

use std::collections::HashMap;

use crate::bench::Profile;
use crate::bench::report::{
    LinkProfile, MeasuredSample, ReplayReport, ReplayTrace, oracle_resolution,
};

#[derive(Debug, Clone, Copy)]
struct ReplayItem {
    class: &'static str,
    size: usize,
    operations: usize,
}

struct Scenario {
    name: &'static str,
    items: &'static [ReplayItem],
    logical_override: Option<u64>,
    concurrency: usize,
}

const SCENARIO_RANDOM_4K_CACHE_OFF: [ReplayItem; 1] = [ReplayItem {
    class: "random",
    size: 4096,
    operations: 20_000,
}];
const SCENARIO_RANDOM_4K_CACHE_32K: [ReplayItem; 1] = [ReplayItem {
    class: "random",
    size: 32768,
    operations: 20_000,
}];
const SCENARIO_SEQUENTIAL_1M: [ReplayItem; 1] = [ReplayItem {
    class: "counter",
    size: 61440,
    operations: 200,
}];
const SCENARIO_METADATA_4K: [ReplayItem; 1] = [ReplayItem {
    class: "dirent",
    size: 4096,
    operations: 5000,
}];
const SCENARIO_MIXED_FS: [ReplayItem; 11] = [
    ReplayItem {
        class: "zero",
        size: 4096,
        operations: 800,
    },
    ReplayItem {
        class: "solid",
        size: 4096,
        operations: 400,
    },
    ReplayItem {
        class: "counter",
        size: 4096,
        operations: 400,
    },
    ReplayItem {
        class: "counter",
        size: 61440,
        operations: 200,
    },
    ReplayItem {
        class: "bitmap",
        size: 8192,
        operations: 400,
    },
    ReplayItem {
        class: "dirent",
        size: 4096,
        operations: 800,
    },
    ReplayItem {
        class: "text",
        size: 4096,
        operations: 600,
    },
    ReplayItem {
        class: "json",
        size: 8192,
        operations: 300,
    },
    ReplayItem {
        class: "random",
        size: 4096,
        operations: 500,
    },
    ReplayItem {
        class: "compressed",
        size: 8192,
        operations: 200,
    },
    ReplayItem {
        class: "sparse-mixed",
        size: 32768,
        operations: 100,
    },
];

const SCENARIOS: [Scenario; 5] = [
    Scenario {
        name: "random-4k-cache-off",
        items: &SCENARIO_RANDOM_4K_CACHE_OFF,
        logical_override: None,
        concurrency: 8,
    },
    Scenario {
        name: "random-4k-cache-32k",
        items: &SCENARIO_RANDOM_4K_CACHE_32K,
        logical_override: Some(4096),
        concurrency: 8,
    },
    Scenario {
        name: "sequential-1m",
        items: &SCENARIO_SEQUENTIAL_1M,
        logical_override: None,
        concurrency: 4,
    },
    Scenario {
        name: "metadata-4k",
        items: &SCENARIO_METADATA_4K,
        logical_override: None,
        concurrency: 8,
    },
    Scenario {
        name: "mixed-fs",
        items: &SCENARIO_MIXED_FS,
        logical_override: None,
        concurrency: 8,
    },
];

pub(super) fn build_replay(samples: &[MeasuredSample<'_>], links: &[LinkProfile]) -> ReplayReport {
    let lookup: HashMap<_, _> = samples
        .iter()
        .map(|sample| ((sample.report.class.as_str(), sample.report.size), *sample))
        .collect();
    let mut traces = Vec::new();
    for scenario in &SCENARIOS {
        for profile in Profile::ALL {
            for link in links {
                if let Some(trace) = replay_trace(scenario, profile, link, &lookup) {
                    traces.push(trace);
                }
            }
        }
    }
    ReplayReport { traces }
}

fn replay_trace(
    scenario: &Scenario,
    profile: Profile,
    link: &LinkProfile,
    lookup: &HashMap<(&str, usize), MeasuredSample<'_>>,
) -> Option<ReplayTrace> {
    let operations: usize = scenario.items.iter().map(|item| item.operations).sum();
    let mut logical_bytes = 0u64;
    let mut policy_wire_bytes = 0u64;
    let mut oracle_wire_bytes = 0u64;
    let mut policy_cpu_ns = 0.0f64;
    let mut oracle_cpu_ns = 0.0f64;

    for item in scenario.items {
        let sample = lookup.get(&(item.class, item.size))?;
        let count = item.operations as u64;
        let logical_per_op = scenario.logical_override.unwrap_or(item.size as u64);
        logical_bytes += count * logical_per_op;

        let resolved = sample.resolve(profile);
        policy_wire_bytes += count * resolved.wire_bytes as u64;
        policy_cpu_ns += count as f64 * resolved.cpu_ns;

        let (oracle_wire, oracle_cpu, _) = oracle_resolution(sample.report, link);
        oracle_wire_bytes += count * oracle_wire as u64;
        oracle_cpu_ns += count as f64 * oracle_cpu;
    }

    let rtt_rounds = operations.div_ceil(scenario.concurrency.max(1)) as f64;
    let policy_wire_time_ns = policy_wire_bytes as f64 * 8.0 / link.bandwidth_bps * 1e9;
    let oracle_wire_time_ns = oracle_wire_bytes as f64 * 8.0 / link.bandwidth_bps * 1e9;
    let policy_time_ns = policy_cpu_ns.max(policy_wire_time_ns) + link.rtt_ns * rtt_rounds;
    let oracle_time_ns = oracle_cpu_ns.max(oracle_wire_time_ns) + link.rtt_ns * rtt_rounds;
    let time_regret = if oracle_time_ns > 0.0 {
        (policy_time_ns - oracle_time_ns) / oracle_time_ns
    } else {
        0.0
    };
    let throughput = if policy_time_ns > 0.0 {
        logical_bytes as f64 / (policy_time_ns / 1e9)
    } else {
        0.0
    };

    Some(ReplayTrace {
        trace: scenario.name.to_owned(),
        profile: profile.label().to_owned(),
        link: link.name.to_owned(),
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
    })
}
