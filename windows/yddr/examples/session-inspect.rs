use std::error::Error;
use std::path::PathBuf;

use yddr::ProcessEvent;
use yddr::ProcessResourceSample;
use yddr::StackReport;
use yddr::WinApiCoverageReport;
use yddr::decode_process_event;
use yddr::module_flag;
use yddr::process_sample_flag;
use yddr::read_session;

fn main() -> Result<(), Box<dyn Error>> {
    let directory = std::env::args_os()
        .nth(1)
        .map(PathBuf::from)
        .ok_or("usage: session-inspect <yddr-session-directory>")?;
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
