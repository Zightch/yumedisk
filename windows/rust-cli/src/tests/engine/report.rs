use std::collections::BTreeMap;
use std::sync::OnceLock;
use std::sync::atomic::Ordering;

use super::model::ALL_TEST_KINDS;
use super::model::TestRun;

const FATAL_LOG_LINES: usize = 48;

pub(crate) fn list_lines() -> Vec<String> {
    let mut lines = vec!["test commands:".to_string()];
    for kind in ALL_TEST_KINDS {
        lines.push(format!(
            "  {:<24} {}",
            kind.command_name(),
            kind.description()
        ));
        lines.push(format!("    {}", kind.usage()));
    }
    lines.push("  stop                      request stop and join test threads".to_string());
    lines.push(
        "  status                    print test counters, progress and diagnostics".to_string(),
    );
    lines.push("  list                      list test commands and parameters".to_string());
    lines.push("  help                      show this help".to_string());
    lines.push("  exit                      stop tests, close session and quit".to_string());
    lines
}

pub(crate) fn print_tests_help() {
    for line in list_lines() {
        println!("{line}");
    }
}

pub(crate) fn print_start(run: &TestRun) {
    println!(
        "test_start kind={} threads={} rounds={} size_bytes={} disposition={} devid={} disks={} name_prefix={:?} stall_ms={} abort_on_stall={}",
        run.config.kind.command_name(),
        run.config.threads,
        run.config.rounds,
        run.config.size_bytes,
        run.config.disposition.text(),
        device_id_text(run.config.device_id),
        run.config.disks,
        run.config.name_prefix,
        run.config.stall_ms,
        run.config.abort_on_stall
    );
}

fn device_id_text(device_id: Option<u32>) -> String {
    device_id
        .map(|device_id| device_id.to_string())
        .unwrap_or_else(|| "auto".to_string())
}

pub(crate) fn print_status(run: &TestRun) {
    let kind = run.config.kind;
    let state = if run.is_stop() {
        "stopping"
    } else if run.threads_alive() == 0 {
        "finished"
    } else {
        "running"
    };
    println!(
        "test_status kind={} state={} threads={} alive={} rounds={} rounds_completed={} delay_ms={} size_bytes={} disposition={} devid={} stall_ms={} abort_on_stall={}",
        kind.command_name(),
        state,
        run.config.threads,
        run.threads_alive(),
        run.config.rounds,
        run.counters.rounds_completed.load(Ordering::Relaxed),
        run.config.delay_ms,
        run.config.size_bytes,
        run.config.disposition.text(),
        device_id_text(run.config.device_id),
        run.config.stall_ms,
        run.config.abort_on_stall
    );
    println!(
        "test_counters create_attempts={} created={} create_retries={} create_contended={} remove_attempts={} removed={} remove_none={} remove_retries={} errors={} open_failures={}",
        run.counters.create_attempts.load(Ordering::Relaxed),
        run.counters.created.load(Ordering::Relaxed),
        run.counters.create_retries.load(Ordering::Relaxed),
        run.counters.create_contended.load(Ordering::Relaxed),
        run.counters.remove_attempts.load(Ordering::Relaxed),
        run.counters.removed.load(Ordering::Relaxed),
        run.counters.remove_none.load(Ordering::Relaxed),
        run.counters.remove_retries.load(Ordering::Relaxed),
        run.counters.errors.load(Ordering::Relaxed),
        run.counters.open_failures.load(Ordering::Relaxed)
    );
    println!(
        "test_latency last_us={} max_us={} elapsed_ms={}",
        run.last_latency_us.load(Ordering::Relaxed),
        run.max_latency_us.load(Ordering::Relaxed),
        run.elapsed_millis()
    );
    println!(
        "test_progress age_ms={} last_progress_ms={} stalled={} stall_reported={}",
        run.progress_age_ms(),
        run.last_progress_ms(),
        run.is_stalled(),
        run.stall_reported.load(Ordering::Relaxed)
    );
    {
        let (last, fatal) = run.last_and_fatal_error();
        println!(
            "test_error last={:?} fatal={:?}",
            last.as_deref(),
            fatal.as_deref()
        );
    }

    let disks = run.context.snapshot_disks();
    println!("test_backend_disks count={}", disks.len());
    let mut lifecycle = BTreeMap::<&str, usize>::new();
    for disk in &disks {
        *lifecycle.entry(disk.lifecycle_text.as_str()).or_insert(0) += 1;
    }
    if lifecycle.is_empty() {
        println!("test_lifecycle state=none");
    } else {
        let distribution = lifecycle
            .iter()
            .map(|(lifecycle, count)| format!("{lifecycle}={count}"))
            .collect::<Vec<_>>()
            .join(",");
        println!("test_lifecycle {distribution}");
    }
    for disk in &disks {
        println!(
            "test_disk devid={} disk_bytes={} sector_size={} read_only={} lifecycle={} online={} pending_write_fragments={} cache_busy={}",
            disk.device_id,
            disk.disk_size_bytes,
            disk.sector_size,
            disk.read_only,
            disk.lifecycle_text,
            disk.online,
            disk.pending_write_fragments,
            disk.cache_busy
        );
    }

    match run.context.diagnostic_snapshot() {
        Some(snapshot) => println!(
            "test_backend_queues event_depth={} event_capacity={} event_available={} disk_map_available={} disk_map_count={} session_available={} session_open={} broken={} closing={} pending_write_fragments={} responses_observed={}",
            snapshot.event_queue_depth,
            snapshot.event_queue_capacity,
            snapshot.event_queue_available,
            snapshot.disk_map_available,
            snapshot.disk_count,
            snapshot.session_available,
            snapshot.session_open,
            snapshot.broken,
            snapshot.closing,
            snapshot.pending_write_fragments_total,
            snapshot.responses_observed
        ),
        None => println!("test_backend_queues state=unavailable"),
    }
    match run.context.worst_disk_wait_state() {
        Some(wait) => println!(
            "test_worst_wait devid={} stage={} generation={} elapsed_ms={} host_callbacks_active={} workers_total={} workers_remaining={}",
            wait.client_token,
            wait.stage,
            wait.generation,
            wait.stage_elapsed_ms,
            wait.host_callbacks_active,
            wait.workers_total,
            wait.workers_remaining
        ),
        None => println!("test_worst_wait state=none"),
    }

    for entry in run.hold_entries.iter().filter_map(OnceLock::get) {
        println!(
            "test_hold index={} devid={} friendly={:?} removed={}",
            entry.index,
            entry.device_id,
            entry.friendly_name,
            entry.removed.load(Ordering::Acquire)
        );
    }

    for line in crate::diagnostics::summary() {
        println!("test_diag {line}");
    }
}

pub(crate) fn print_fatal_backend(run: &TestRun) {
    let debug_snapshot = run.context.snapshot();
    let debug_ok = debug_snapshot.is_some();
    let error_text = if debug_ok {
        None
    } else {
        Some("session-not-open".to_string())
    };
    println!(
        "test_fatal_debug_snapshot ok={} error={:?} disk_count={}",
        debug_ok,
        error_text,
        debug_snapshot
            .as_ref()
            .map(|snapshot| snapshot.disks.len())
            .unwrap_or(0)
    );
    if let Some(debug_snapshot) = debug_snapshot {
        println!("test_fatal_session {}", debug_snapshot.session_state_text);
        for disk in &debug_snapshot.disks {
            println!(
                "test_fatal_debug_disk devid={} lifecycle={} online={} disk_bytes={}",
                disk.device_id, disk.lifecycle_text, disk.online, disk.disk_size_bytes
            );
        }
    }
    let log_lines = run.context.log_lines();
    let start = log_lines.len().saturating_sub(FATAL_LOG_LINES);
    for line in &log_lines[start..] {
        println!("test_fatal_backend_log {line}");
    }
}
