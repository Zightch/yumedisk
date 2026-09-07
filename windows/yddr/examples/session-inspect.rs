use std::collections::BTreeMap;
use std::collections::BTreeSet;
use std::error::Error;
use std::path::PathBuf;

use yddr::EventRecord;
use yddr::ProcessEvent;
use yddr::ProcessResourceSample;
use yddr::ProductEvent;
use yddr::StackReport;
use yddr::WinApiCoverageReport;
use yddr::decode_process_event;
use yddr::decode_product_event;
use yddr::decode_winapi_event;
use yddr::module_flag;
use yddr::process_sample_flag;
use yddr::read_session;
use yddr::winapi_event_flag;

fn main() -> Result<(), Box<dyn Error>> {
    let mut arguments = std::env::args_os().skip(1);
    let directory = arguments.next().map(PathBuf::from).ok_or(
        "usage: session-inspect <yddr-session-directory> [--coverage-details] [--winapi-details]",
    )?;
    let mut coverage_details = false;
    let mut winapi_details = false;
    for argument in arguments {
        if argument == "--coverage-details" {
            coverage_details = true;
        } else if argument == "--winapi-details" {
            winapi_details = true;
        } else {
            return Err(
                "usage: session-inspect <yddr-session-directory> [--coverage-details] [--winapi-details]"
                    .into(),
            );
        }
    }
    let readback = read_session(&directory)?;
    let events = readback
        .event_files
        .iter()
        .map(|file| file.events.len() as u64)
        .sum::<u64>();
    println!(
        "session complete={} generation={} events={} dictionaries={} truncated_events={} truncated_dictionary={}",
        readback.complete,
        readback.manifest.session_generation,
        events,
        readback.dictionary.records.len(),
        readback
            .event_files
            .iter()
            .filter(|file| file.truncated_tail)
            .count(),
        readback.dictionary.truncated_tail
    );

    let mut samples = Vec::new();
    let mut module_loads = 0u64;
    let mut module_unloads = 0u64;
    let mut sampler_errors = 0u64;
    for event in readback.event_files.iter().flat_map(|file| &file.events) {
        match decode_process_event(event)? {
            Some(ProcessEvent::ResourceSample(sample)) => samples.push(*sample),
            Some(ProcessEvent::ModuleLoad(_)) => module_loads += 1,
            Some(ProcessEvent::ModuleUnload(_)) => module_unloads += 1,
            Some(ProcessEvent::SamplerError(_)) => sampler_errors += 1,
            None => {}
        }
    }
    print_process_summary(&samples, module_loads, module_unloads, sampler_errors);
    print_product_diagnostics(
        readback
            .event_files
            .iter()
            .flat_map(|file| file.events.iter()),
    )?;
    print_application_diagnostics(
        readback
            .event_files
            .iter()
            .flat_map(|file| file.events.iter()),
        &readback.dictionary.records,
    )?;
    print_winapi_volume(
        readback
            .event_files
            .iter()
            .flat_map(|file| file.events.iter()),
        winapi_details,
    )?;

    let stacks = StackReport::from_session(&readback)?;
    let modules_with_path_hash = stacks
        .modules
        .iter()
        .filter(|module| module.flags & module_flag::PATH_HASH != 0)
        .count();
    let modules_with_build_id = stacks
        .modules
        .iter()
        .filter(|module| module.flags & module_flag::BUILD_ID != 0)
        .count();
    let modules_with_pdb = stacks
        .modules
        .iter()
        .filter(|module| module.flags & module_flag::PDB_ID != 0)
        .count();
    let native_intervals = stacks
        .module_intervals
        .iter()
        .filter(|interval| interval.observed_by_winapi)
        .count();
    let frame_count = stacks
        .event_stacks
        .iter()
        .map(|stack| stack.frames.len())
        .sum::<usize>();
    let mapped_frames = stacks
        .event_stacks
        .iter()
        .flat_map(|stack| &stack.frames)
        .filter(|frame| {
            frame.module_base_address.is_some() && frame.relative_virtual_address.is_some()
        })
        .count();
    let identified_frames = stacks
        .event_stacks
        .iter()
        .flat_map(|stack| &stack.frames)
        .filter(|frame| frame.module_id.is_some())
        .count();
    println!(
        "modules identities={} path_hash={} build_id={} pdb={} intervals={} native_intervals={}",
        stacks.modules.len(),
        modules_with_path_hash,
        modules_with_build_id,
        modules_with_pdb,
        stacks.module_intervals.len(),
        native_intervals
    );
    println!(
        "stacks events={} frames={} mapped_frames={} identified_frames={} symbolized_frames={} issues={}",
        stacks.event_stacks.len(),
        frame_count,
        mapped_frames,
        identified_frames,
        stacks
            .event_stacks
            .iter()
            .flat_map(|stack| &stack.frames)
            .filter(|frame| frame.symbol.is_some())
            .count(),
        stacks.issues.len()
    );
    for issue in &stacks.issues {
        println!("stack_issue {issue:?}");
    }

    let coverage = WinApiCoverageReport::from_session(&readback)?;
    println!(
        "coverage total={} hooked={} excluded={} unknown={} failed={} dynamic={}",
        coverage.entries.len(),
        coverage.hooked,
        coverage.excluded,
        coverage.unknown,
        coverage.failed,
        coverage.dynamic
    );
    if coverage_details {
        print!("{}", coverage.render());
    }
    Ok(())
}

fn print_application_diagnostics<'a>(
    events: impl Iterator<Item = &'a EventRecord>,
    dictionaries: &[yddr::DictionaryRecord],
) -> Result<(), Box<dyn Error>> {
    let strings = dictionaries
        .iter()
        .filter_map(|record| record.public_string_value().map(|value| (record.id(), value)))
        .collect::<BTreeMap<_, _>>();
    for event in events {
        let Some(ProductEvent::Instant(point)) = decode_product_event(event)? else {
            continue;
        };
        if point.boundary == yddr::runtime_boundary::ERROR_MAPPING && point.action == 1 {
            println!(
                "app_error code={} detail={} detail_bytes={} incident={} stack={}",
                strings.get(&(point.operation_kind as u64)).copied().unwrap_or("<missing>"),
                strings.get(&point.offset).copied().unwrap_or("<none>"),
                point.value,
                event.header.incident_id,
                event.header.stack_id,
            );
            continue;
        }
        if point.boundary != yddr::runtime_boundary::APPLICATION_REQUEST {
            continue;
        }
        match point.action {
            100 => println!(
                "app_matrix phase={} endpoints={} sessions={} incident={} stack={}",
                point.operation_kind,
                point.offset,
                point.length,
                event.header.incident_id,
                event.header.stack_id,
            ),
            101 => println!(
                "app_endpoint phase={} index={} url={} state={} state_id={} sessions={} incident={} stack={}",
                point.lane,
                point.value,
                strings.get(&point.size_bytes).copied().unwrap_or("<missing>"),
                endpoint_phase_name(point.flags),
                point.offset,
                point.length,
                event.header.incident_id,
                event.header.stack_id,
            ),
            102 => println!(
                "app_session phase={} logical_id={} endpoint={} state={} binding_generation={} wire_session_id={} incident={} stack={}",
                point.lane,
                point.offset,
                strings.get(&point.size_bytes).copied().unwrap_or("<missing>"),
                session_phase_name(point.flags),
                point.length,
                point.value,
                event.header.incident_id,
                event.header.stack_id,
            ),
            103 => println!(
                "app_session_meta phase={} logical_id={} state={} revision={} binding_generation={} desired_open={} reconnect_auto={} incident={} stack={}",
                point.lane,
                point.value,
                session_phase_name(point.flags),
                point.offset,
                point.length,
                (point.flags >> 16) & 1,
                (point.flags >> 17) & 1,
                event.header.incident_id,
                event.header.stack_id,
            ),
            _ => {}
        }
    }
    Ok(())
}

fn endpoint_phase_name(code: u32) -> &'static str {
    match code { 0 => "offline", 1 => "connecting", 2 => "online", 3 => "one-shot-reconnecting", 4 => "auto-reconnecting", 5 => "closing", _ => "unknown" }
}

fn session_phase_name(code: u32) -> &'static str {
    match code & 0xff { 0 => "detached", 1 => "waiting-connection", 2 => "authenticating", 3 => "opening", 4 => "describing", 5 => "ready", 6 => "retry-waiting", 7 => "closing", 8 => "terminal", _ => "unknown" }
}

fn print_winapi_volume<'a>(
    events: impl Iterator<Item = &'a EventRecord>,
    details: bool,
) -> Result<(), Box<dyn Error>> {
    let mut records = 0u64;
    let mut aggregate_records = 0u64;
    let mut aggregate_calls = 0u64;
    let mut sampled_details = 0u64;
    let mut aggregate_duration_ticks = 0u64;
    let mut aggregate_max_ticks = 0u64;
    let mut aggregate_outcomes = [0u64; 7];
    let mut volume = BTreeMap::<(u16, u8, u32, u8, u32), (u64, u64)>::new();
    for event in events {
        let Some(winapi) = decode_winapi_event(event)? else {
            continue;
        };
        records = records.saturating_add(1);
        let category = if winapi.flags & yddr::winapi_event_flag::AGGREGATE != 0 {
            2
        } else if winapi.flags & yddr::winapi_event_flag::SAMPLED != 0 {
            1
        } else if winapi.flags & yddr::winapi_event_flag::INCIDENT_ACTIVE != 0 {
            3
        } else {
            0
        };
        let represented = if category == 2 { winapi.object } else { 1 };
        let command_present = u8::from(winapi.flags & yddr::winapi_event_flag::DEVICE_COMMAND != 0);
        let entry = volume
            .entry((
                winapi.api.raw(),
                category,
                winapi.control_code,
                command_present,
                winapi.device_command,
            ))
            .or_default();
        entry.0 = entry.0.saturating_add(1);
        entry.1 = entry.1.saturating_add(represented);
        if winapi.flags & yddr::winapi_event_flag::SAMPLED != 0 {
            sampled_details = sampled_details.saturating_add(1);
        }
        if winapi.flags & yddr::winapi_event_flag::AGGREGATE == 0 {
            continue;
        }
        aggregate_records = aggregate_records.saturating_add(1);
        aggregate_calls = aggregate_calls.saturating_add(winapi.object);
        aggregate_duration_ticks = aggregate_duration_ticks.saturating_add(winapi.auxiliary);
        aggregate_max_ticks = aggregate_max_ticks.max(event.header.result_code.max(0) as u64);
        if let Some(outcome) = aggregate_outcomes.get_mut(winapi.control_code as usize) {
            *outcome = outcome.saturating_add(winapi.object);
        }
    }
    println!(
        "winapi records={} aggregate_records={} aggregate_calls={} sampled_details={} aggregate_duration_ticks={} aggregate_max_ticks={} aggregate_success={} aggregate_timeout={} aggregate_abandoned={} aggregate_alerted={} aggregate_would_block={} aggregate_pending={} aggregate_expected={}",
        records,
        aggregate_records,
        aggregate_calls,
        sampled_details,
        aggregate_duration_ticks,
        aggregate_max_ticks,
        aggregate_outcomes[0],
        aggregate_outcomes[1],
        aggregate_outcomes[2],
        aggregate_outcomes[3],
        aggregate_outcomes[4],
        aggregate_outcomes[5],
        aggregate_outcomes[6],
    );
    if details {
        for (
            (api, category, control_code, command_present, device_command),
            (stored, represented),
        ) in volume
        {
            println!(
                "winapi_volume api={api} category={category} control_code={control_code} command_present={command_present} device_command={device_command} stored={stored} represented={represented}"
            );
        }
    }
    Ok(())
}

fn print_product_diagnostics<'a>(
    events: impl Iterator<Item = &'a EventRecord>,
) -> Result<(), Box<dyn Error>> {
    let mut incident_ids = BTreeSet::new();
    let mut product_incidents = 0u64;
    let mut winapi_incident_starts = 0u64;
    let mut summaries = 0u64;
    let mut snapshots = 0u64;
    let mut unavailable = 0u64;
    let mut failed = 0u64;
    let mut budget_exceeded = 0u64;
    for event in events {
        match decode_product_event(event)? {
            Some(ProductEvent::Incident(incident)) => {
                product_incidents = product_incidents.saturating_add(1);
                if event.header.incident_id != 0 {
                    incident_ids.insert(event.header.incident_id);
                }
                println!(
                    "incident id={} kind={} severity={} flags=0x{:08X} trigger_code={} result={}",
                    event.header.incident_id,
                    incident.incident_kind,
                    incident.severity.raw(),
                    incident.flags,
                    incident.trigger_code,
                    event.header.result_code,
                );
            }
            Some(ProductEvent::Snapshot(snapshot)) => {
                snapshots = snapshots.saturating_add(1);
                let value = snapshot.snapshot();
                if value.flags() & yddr::snapshot_flag::UNAVAILABLE != 0 {
                    unavailable = unavailable.saturating_add(1);
                }
                if value.flags() & yddr::snapshot_flag::FAILED != 0 {
                    failed = failed.saturating_add(1);
                }
                if value.flags() & yddr::snapshot_flag::BUDGET_EXCEEDED != 0 {
                    budget_exceeded = budget_exceeded.saturating_add(1);
                }
                let entries = value
                    .entries()
                    .iter()
                    .map(|entry| {
                        format!("{}:{}:0x{:08X}", entry.field_id, entry.value, entry.flags)
                    })
                    .collect::<Vec<_>>()
                    .join(",");
                println!(
                    "snapshot incident_id={} snapshot_id={} source={} kind={} flags=0x{:08X} entries=[{}]",
                    event.header.incident_id,
                    snapshot.snapshot_id(),
                    value.source_id(),
                    value.snapshot_kind(),
                    value.flags(),
                    entries,
                );
            }
            Some(ProductEvent::IncidentSummary(summary)) => {
                summaries = summaries.saturating_add(1);
                if event.header.incident_id != 0 {
                    incident_ids.insert(event.header.incident_id);
                }
                println!(
                    "incident_summary id={} kind={} close_reason={} flags=0x{:08X} triggers={} product_events={} winapi_events={} process_events={} snapshots_requested={} snapshots_captured={} snapshots_unavailable={} snapshots_failed={} snapshots_dropped={} started_ticks={} ended_ticks={}",
                    event.header.incident_id,
                    summary.incident_kind,
                    summary.close_reason,
                    summary.flags,
                    summary.trigger_count,
                    summary.product_events,
                    summary.winapi_events,
                    summary.process_events,
                    summary.snapshot_requested,
                    summary.snapshot_captured,
                    summary.snapshot_unavailable,
                    summary.snapshot_failed,
                    summary.snapshot_dropped,
                    summary.started_ticks,
                    summary.ended_ticks,
                );
            }
            _ => {}
        }
        if let Some(winapi) = decode_winapi_event(event)?
            && winapi.flags & winapi_event_flag::INCIDENT_START != 0
        {
            winapi_incident_starts = winapi_incident_starts.saturating_add(1);
            if event.header.incident_id != 0 {
                incident_ids.insert(event.header.incident_id);
            }
            println!(
                "winapi_incident_start id={} api={} domain={} flags=0x{:08X} duration_ticks={} auxiliary={} raw_error={} last_error={} wsa_error={} result={}",
                event.header.incident_id,
                winapi.api.raw(),
                winapi.domain.raw(),
                winapi.flags,
                event.header.duration_ticks,
                winapi.auxiliary,
                winapi.raw_error,
                winapi.last_error,
                winapi.wsa_error,
                event.header.result_code,
            );
        }
    }
    println!(
        "diagnostics incident_ids={} product_incidents={} winapi_incident_starts={} summaries={} snapshots={} unavailable={} failed={} budget_exceeded={}",
        incident_ids.len(),
        product_incidents,
        winapi_incident_starts,
        summaries,
        snapshots,
        unavailable,
        failed,
        budget_exceeded
    );
    Ok(())
}

fn print_process_summary(
    samples: &[ProcessResourceSample],
    module_loads: u64,
    module_unloads: u64,
    sampler_errors: u64,
) {
    let initial = samples
        .iter()
        .filter(|sample| sample.flags & process_sample_flag::INITIAL != 0)
        .count();
    let final_samples = samples
        .iter()
        .filter(|sample| sample.flags & process_sample_flag::FINAL != 0)
        .count();
    let min_working_set = samples
        .iter()
        .map(|sample| sample.working_set_bytes)
        .min()
        .unwrap_or_default();
    let max_working_set = samples
        .iter()
        .map(|sample| sample.working_set_bytes)
        .max()
        .unwrap_or_default();
    let min_private = samples
        .iter()
        .map(|sample| sample.private_bytes)
        .min()
        .unwrap_or_default();
    let max_private = samples
        .iter()
        .map(|sample| sample.private_bytes)
        .max()
        .unwrap_or_default();
    println!(
        "process samples={} initial={} final={} module_loads={} module_unloads={} sampler_errors={} working_set_min={} working_set_max={} private_min={} private_max={}",
        samples.len(),
        initial,
        final_samples,
        module_loads,
        module_unloads,
        sampler_errors,
        min_working_set,
        max_working_set,
        min_private,
        max_private
    );
}
