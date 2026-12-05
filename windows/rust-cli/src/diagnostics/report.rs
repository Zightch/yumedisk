use std::path::Path;

use yddr::DiagnosticProviderState;
use yddr::DiagnosticState;
use yddr::ProcessObserverState;
use yddr::ProcessObserverStatus;
use yddr::WinApiObserverState;
use yddr::WinApiObserverStatus;

use super::DiagnosticSnapshot;

pub(super) fn render(snapshot: &DiagnosticSnapshot) -> Vec<String> {
    let status = &snapshot.status;
    let mut lines = vec![format!(
        "diag state={} generation={} log_root={} session_id={} session_dir={} shutdown_requested={}",
        diagnostic_state_name(status.state),
        status.generation,
        quote_path(&snapshot.log_root),
        status
            .session
            .as_ref()
            .map(|session| session.session_id.to_string())
            .unwrap_or_else(|| "none".to_string()),
        status
            .session
            .as_ref()
            .map(|session| quote_path(&session.directory))
            .unwrap_or_else(|| "none".to_string()),
        status.shutdown_requested
    )];
    for provider in &status.providers {
        lines.push(format!(
            "diag_provider name={} state={} last_error={}",
            provider.name,
            provider_state_name(provider.state),
            provider
                .last_error
                .as_deref()
                .map(quote_text)
                .unwrap_or_else(|| "none".to_string())
        ));
    }
    lines.push(format!(
        "diag_winapi_sidecar dll_path={}",
        quote_path(&snapshot.winapi_dll)
    ));
    if let Some(recorder) = &status.recorder {
        lines.push(format!(
            "diag_recorder normal_enqueued={} critical_enqueued={} normal_dropped_full={} critical_dropped_full={} dropped_closed={} dropped_stale_generation={} dropped_capacity={} dropped_collector_failed={} normal_max_depth={} critical_max_depth={}",
            recorder.normal_enqueued,
            recorder.critical_enqueued,
            recorder.normal_dropped_full,
            recorder.critical_dropped_full,
            recorder.dropped_closed,
            recorder.dropped_stale_generation,
            recorder.dropped_capacity,
            recorder.dropped_collector_failed,
            recorder.normal_max_depth,
            recorder.critical_max_depth
        ));
    }
    lines.push(format!(
        "diag_incident generation={} active_incident_id={} incidents_started={} triggers_joined={} snapshots_requested={} snapshots_captured={} snapshots_unavailable={} snapshots_failed={} snapshots_dropped={} summaries_written={} registered_snapshot_providers={} worker_state={:?} activation_notifications_dropped={}",
        status.incidents.generation,
        status.incidents.active_incident_id,
        status.incidents.incidents_started,
        status.incidents.incident_triggers_joined,
        status.incidents.snapshots_requested,
        status.incidents.snapshots_captured,
        status.incidents.snapshots_unavailable,
        status.incidents.snapshots_failed,
        status.incidents.snapshots_dropped,
        status.incidents.summaries_written,
        status.incidents.registered_snapshot_providers,
        status.incidents.worker_state,
        status.incidents.activation_notifications_dropped,
    ));
    lines.push(format!(
        "diag_budget registered={} expirations={}",
        status.budget.registered, status.budget.expirations
    ));
    for probe in &status.budget.probes {
        lines.push(format!(
            "diag_budget_probe name={} active={} stage={} elapsed_ms={} budget_ms={} expirations={} last_expired_stage={} last_expired_elapsed_ms={}",
            probe.name,
            bool_text(probe.active),
            probe.stage,
            probe.elapsed_ms,
            probe.budget_ms,
            probe.expirations,
            probe.last_expired_stage,
            probe.last_expired_elapsed_ms
        ));
    }
    lines.push(render_process_status(&snapshot.process_status));
    match &snapshot.winapi_status {
        Ok(Some(native)) => lines.push(render_winapi_status(native)),
        Ok(None) => lines.push("diag_winapi state=not_loaded".to_string()),
        Err(error) => lines.push(format!(
            "diag_winapi state=status_failed error={}",
            quote_text(error)
        )),
    }
    if let Some(failure) = &status.failure {
        lines.push(format!(
            "diag_failure stage={:?} message={}",
            failure.stage,
            quote_text(&failure.message)
        ));
    }
    lines
}

fn render_process_status(status: &ProcessObserverStatus) -> String {
    format!(
        "diag_process state={} generation={} samples_collected={} samples_emitted={} samples_unchanged={} sample_failures={} module_loads={} module_unloads={} active_modules={} module_failures={} last_system_error={} last_error={}",
        process_state_name(status.state),
        status.generation,
        status.samples_collected,
        status.samples_emitted,
        status.samples_unchanged,
        status.sample_failures,
        status.module_loads,
        status.module_unloads,
        status.active_modules,
        status.module_failures,
        status.last_system_error,
        status
            .last_error
            .as_deref()
            .map(quote_text)
            .unwrap_or_else(|| "none".to_string())
    )
}

fn render_winapi_status(status: &WinApiObserverStatus) -> String {
    format!(
        "diag_winapi state={} abi={}.{} generation={} events_emitted={} dropped_ring={} dropped_host={} dropped_pending={} dropped_coverage={} hooks={} modules={} ring_depth={} ring_capacity={} pending_depth={} in_flight_hooks={} coverage_total={} coverage_hooked={} coverage_excluded={} coverage_unknown={} coverage_dynamic={} coverage_capacity={} last_result={} system_error={}",
        winapi_state_name(status.state),
        status.abi.major,
        status.abi.minor,
        status.session_generation,
        status.events_emitted,
        status.dropped_ring,
        status.dropped_host,
        status.dropped_pending,
        status.dropped_coverage,
        status.hook_count,
        status.module_count,
        status.ring_depth,
        status.ring_capacity,
        status.pending_depth,
        status.in_flight_hooks,
        status.coverage_total,
        status.coverage_hooked,
        status.coverage_excluded,
        status.coverage_unknown,
        status.coverage_dynamic,
        status.coverage_capacity,
        status.last_result,
        status.system_error
    )
}

fn bool_text(value: bool) -> &'static str {
    if value { "true" } else { "false" }
}

fn diagnostic_state_name(state: DiagnosticState) -> &'static str {
    match state {
        DiagnosticState::Stopped => "stopped",
        DiagnosticState::Starting => "starting",
        DiagnosticState::Running => "running",
        DiagnosticState::Stopping => "stopping",
        DiagnosticState::Failed => "failed",
    }
}

fn provider_state_name(state: DiagnosticProviderState) -> &'static str {
    match state {
        DiagnosticProviderState::Unavailable => "unavailable",
        DiagnosticProviderState::Stopped => "stopped",
        DiagnosticProviderState::Starting => "starting",
        DiagnosticProviderState::Running => "running",
        DiagnosticProviderState::Stopping => "stopping",
        DiagnosticProviderState::Failed => "failed",
        DiagnosticProviderState::Shutdown => "shutdown",
    }
}

fn process_state_name(state: ProcessObserverState) -> &'static str {
    match state {
        ProcessObserverState::Stopped => "stopped",
        ProcessObserverState::Starting => "starting",
        ProcessObserverState::Running => "running",
        ProcessObserverState::Stopping => "stopping",
        ProcessObserverState::Failed => "failed",
        ProcessObserverState::Shutdown => "shutdown",
    }
}

fn winapi_state_name(state: WinApiObserverState) -> String {
    match state {
        WinApiObserverState::Uninitialized => "uninitialized".to_string(),
        WinApiObserverState::Initialized => "initialized".to_string(),
        WinApiObserverState::Running => "running".to_string(),
        WinApiObserverState::Stopping => "stopping".to_string(),
        WinApiObserverState::Shutdown => "shutdown".to_string(),
        WinApiObserverState::Failed => "failed".to_string(),
        WinApiObserverState::Unknown(value) => format!("unknown-{value}"),
    }
}

fn quote_path(path: &Path) -> String {
    quote_text(&path.to_string_lossy())
}

fn quote_text(text: &str) -> String {
    let mut quoted = String::with_capacity(text.len() + 2);
    quoted.push('"');
    for character in text.chars() {
        match character {
            '\\' => quoted.push_str("\\\\"),
            '"' => quoted.push_str("\\\""),
            '\n' => quoted.push_str("\\n"),
            '\r' => quoted.push_str("\\r"),
            '\t' => quoted.push_str("\\t"),
            character if character.is_control() => quoted.push(' '),
            character => quoted.push(character),
        }
    }
    quoted.push('"');
    quoted
}

#[cfg(test)]
mod tests {
    use std::path::PathBuf;

    use yddr::DiagnosticProviderState;
    use yddr::DiagnosticProviderStatus;
    use yddr::DiagnosticState;
    use yddr::DiagnosticStatus;
    use yddr::ProcessObserverState;
    use yddr::ProcessObserverStatus;

    use super::super::DiagnosticSnapshot;
    use super::render;

    #[test]
    fn report_names_unavailable_sidecar_and_escapes_paths() {
        let snapshot = DiagnosticSnapshot {
            status: DiagnosticStatus {
                state: DiagnosticState::Stopped,
                generation: 0,
                session: None,
                providers: vec![DiagnosticProviderStatus {
                    name: "winapi".to_string(),
                    state: DiagnosticProviderState::Unavailable,
                    last_error: None,
                }],
                recorder: None,
                incidents: Default::default(),
                budget: Default::default(),
                failure: None,
                shutdown_requested: false,
            },
            log_root: PathBuf::from("C:\\Users\\0\\.yumedisk\\log"),
            winapi_dll: PathBuf::from("C:\\probe \"quoted\"\\yddr-winapi.dll"),
            process_status: ProcessObserverStatus {
                state: ProcessObserverState::Stopped,
                generation: 0,
                samples_collected: 0,
                samples_emitted: 0,
                samples_unchanged: 0,
                sample_failures: 0,
                module_loads: 0,
                module_unloads: 0,
                active_modules: 0,
                module_failures: 0,
                last_system_error: 0,
                last_error: None,
            },
            winapi_status: Ok(None),
        };

        let lines = render(&snapshot);
        assert!(lines[0].contains("state=stopped"));
        assert!(lines[1].contains("state=unavailable"));
        assert!(lines[2].contains("\\\"quoted\\\""));
        assert!(lines[3].starts_with("diag_incident generation=0"));
        assert_eq!(lines[4], "diag_budget registered=0 expirations=0");
        assert!(lines[5].starts_with("diag_process state=stopped"));
        assert_eq!(lines[6], "diag_winapi state=not_loaded");
    }
}
