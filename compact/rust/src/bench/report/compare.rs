//! Compare the measured candidates and aggregate policy costs against a baseline.
use super::{PolicyReport, Report};
use std::collections::HashMap;

/// Compare against a saved baseline. Returns human-readable regressions.
pub fn compare_report(
    current: &Report,
    baseline: &Report,
    tolerance: f64,
    compare_timing: bool,
) -> Result<Vec<String>, String> {
    if current.schema != baseline.schema {
        return Err(format!(
            "incompatible report schema: baseline {} vs current {}",
            baseline.schema, current.schema
        ));
    }
    let mut regressions = Vec::new();
    // A label/size pair can occur more than once. Match occurrences in
    // corpus order instead of comparing every item against the last one.
    let mut baseline_samples: HashMap<(&str, usize), Vec<_>> = HashMap::new();
    for sample in baseline.samples.iter().rev() {
        baseline_samples
            .entry((&sample.class, sample.size))
            .or_default()
            .push(sample);
    }

    for sample in &current.samples {
        let Some(previous) = baseline_samples
            .get_mut(&(sample.class.as_str(), sample.size))
            .and_then(Vec::pop)
        else {
            continue;
        };
        for candidate in &sample.candidates {
            let Some(old) = previous
                .candidates
                .iter()
                .find(|old| old.code == candidate.code)
            else {
                continue;
            };
            if old.representable && !candidate.representable {
                regressions.push(format!(
                    "{}/{}/{} no longer representable",
                    sample.class, sample.size, candidate.candidate
                ));
                continue;
            }
            if let (Some(new_wire), Some(old_wire)) = (candidate.wire_bytes, old.wire_bytes) {
                if old_wire > 0 {
                    let change = (new_wire as f64 - old_wire as f64) / old_wire as f64;
                    if change > tolerance {
                        regressions.push(format!(
                            "{}/{}/{} wire_bytes {} -> {} (+{:.2}%)",
                            sample.class,
                            sample.size,
                            candidate.candidate,
                            old_wire,
                            new_wire,
                            change * 100.0
                        ));
                    }
                }
            }
            if compare_timing {
                compare_timing_field(
                    &mut regressions,
                    &format!(
                        "{}/{}/{} encode_median_ns",
                        sample.class, sample.size, candidate.candidate
                    ),
                    old.encode_ns.as_ref().map(|stats| stats.median_ns),
                    candidate.encode_ns.as_ref().map(|stats| stats.median_ns),
                    tolerance,
                );
                compare_timing_field(
                    &mut regressions,
                    &format!(
                        "{}/{}/{} decode_median_ns",
                        sample.class, sample.size, candidate.candidate
                    ),
                    old.decode_ns.as_ref().map(|stats| stats.median_ns),
                    candidate.decode_ns.as_ref().map(|stats| stats.median_ns),
                    tolerance,
                );
            }
        }
    }

    let baseline_policy: HashMap<(&str, &str), &PolicyReport> = baseline
        .policy
        .iter()
        .map(|entry| ((entry.profile.as_str(), entry.link.as_str()), entry))
        .collect();
    for entry in &current.policy {
        let key = (entry.profile.as_str(), entry.link.as_str());
        let Some(old) = baseline_policy.get(&key) else {
            continue;
        };
        if entry.byte_regret > old.byte_regret + tolerance {
            regressions.push(format!(
                "{}/{} byte_regret {:.4} -> {:.4}",
                entry.profile, entry.link, old.byte_regret, entry.byte_regret
            ));
        }
        if compare_timing && entry.time_regret > old.time_regret + tolerance {
            regressions.push(format!(
                "{}/{} time_regret {:.4} -> {:.4}",
                entry.profile, entry.link, old.time_regret, entry.time_regret
            ));
        }
    }
    Ok(regressions)
}

fn compare_timing_field(
    regressions: &mut Vec<String>,
    name: &str,
    old: Option<f64>,
    new: Option<f64>,
    tolerance: f64,
) {
    let (Some(old), Some(new)) = (old, new) else {
        return;
    };
    // Skip sub-2 µs measurements where clock noise dominates.
    if old < 2_000.0 {
        return;
    }
    let change = (new - old) / old;
    if change > tolerance {
        regressions.push(format!(
            "{name} {old:.1} -> {new:.1} (+{:.2}%)",
            change * 100.0
        ));
    }
}
