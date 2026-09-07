mod resource;

use std::fs;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::OnceLock;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::time::Duration;

use network_core::client::{MatrixDiagnosticSnapshot, NetworkRuntime};
use yddr::DiagnosticContext;
use yddr::DiagnosticManagerConfig;
use yddr::DiagnosticProvider;
use yddr::DiagnosticSessionManager;
use yddr::DiagnosticState;
use yddr::DictionaryRecord;
use yddr::EventPriority;
use yddr::IncidentEvent;
use yddr::IncidentSeverity;
use yddr::ProcessObserver;
use yddr::RuntimePoint;
use yddr::WinApiObserver;
use yddr::WinApiObserverState;
use yddr::diagnostic_hub;
use yddr::incident_kind;
use yddr::install_process_session_manager;
use yddr::product_recorder;
use yddr::runtime_boundary;

const LOG_DIRECTORY_NAME: &str = "log";
pub(crate) const STATUS_CHANGED_EVENT: &str = "diagnostic-status-changed";

static DIAGNOSTICS: OnceLock<DiagnosticsRuntime> = OnceLock::new();

struct DiagnosticsRuntime {
    manager: &'static DiagnosticSessionManager,
    log_root: PathBuf,
    shutdown_started: AtomicBool,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum DiagnosticControlState {
    Stopped,
    Starting,
    Running,
    Stopping,
    Failed,
}

impl DiagnosticControlState {
    pub(crate) const fn as_str(self) -> &'static str {
        match self {
            Self::Stopped => "stopped",
            Self::Starting => "starting",
            Self::Running => "running",
            Self::Stopping => "stopping",
            Self::Failed => "failed",
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct DiagnosticControlSnapshot {
    pub state: DiagnosticControlState,
    pub started_at_unix_ms: Option<i64>,
    pub session_directory: Option<String>,
    pub log_root: String,
    pub failure_message: Option<String>,
    pub can_start: bool,
    pub can_stop: bool,
    pub busy: bool,
    pub cleanup_required: bool,
}

pub(crate) fn install() -> Result<(), String> {
    if DIAGNOSTICS.get().is_some() {
        return Ok(());
    }

    let yumedisk_root = crate::host_paths::resolve_yumedisk_root()
        .ok_or_else(|| "cannot resolve the user home directory for YDDR".to_string())?;
    let winapi_path = resource::deploy(&yumedisk_root)?;
    let log_root = yumedisk_root.join(LOG_DIRECTORY_NAME);
    fs::create_dir_all(&log_root)
        .map_err(|error| format!("cannot create YDDR log directory {:?}: {error}", log_root))?;

    let observer = WinApiObserver::load(&winapi_path)
        .map_err(|error| format!("cannot load embedded YDDR WinAPI observer: {error}"))?;
    let observer_status = observer
        .status()
        .map_err(|error| format!("cannot query embedded YDDR WinAPI observer: {error}"))?;
    if observer_status.state != WinApiObserverState::Initialized {
        return Err(format!(
            "embedded YDDR WinAPI observer has unexpected state: {:?}",
            observer_status.state
        ));
    }

    let providers = vec![
        Arc::new(ProcessObserver::default()) as Arc<dyn DiagnosticProvider>,
        observer as Arc<dyn DiagnosticProvider>,
    ];
    let manager = install_process_session_manager(
        DiagnosticManagerConfig::new(&log_root, "tauri-client")
            .with_lifecycle_timeout(Duration::from_secs(60)),
        providers,
    )
    .map_err(|error| format!("cannot install tauri-client YDDR framework: {error}"))?;
    if manager.status().state != DiagnosticState::Stopped {
        return Err("tauri-client YDDR framework did not remain stopped after install".to_string());
    }

    DIAGNOSTICS
        .set(DiagnosticsRuntime {
            manager,
            log_root,
            shutdown_started: AtomicBool::new(false),
        })
        .map_err(|_| "tauri-client YDDR framework was concurrently installed".to_string())
}

pub(crate) fn query_status() -> Result<DiagnosticControlSnapshot, String> {
    Ok(snapshot(runtime()?))
}

pub(crate) fn start() -> Result<DiagnosticControlSnapshot, String> {
    let runtime = runtime()?;
    runtime
        .manager
        .start()
        .map_err(|error| format!("cannot start diagnostics: {error}"))?;
    Ok(snapshot(runtime))
}

pub(crate) fn stop() -> Result<DiagnosticControlSnapshot, String> {
    let runtime = runtime()?;
    runtime
        .manager
        .stop_with_cleanup_retry()
        .map_err(|error| format!("cannot stop diagnostics: {error}"))?;
    Ok(snapshot(runtime))
}

pub(crate) fn shutdown() -> Result<(), String> {
    let Some(runtime) = DIAGNOSTICS.get() else {
        return Ok(());
    };
    if runtime.shutdown_started.swap(true, Ordering::AcqRel) {
        return Ok(());
    }

    runtime
        .manager
        .shutdown()
        .map(|_| ())
        .map_err(|error| format!("cannot shut down diagnostics: {error}"))
}

/// Records a fixed incident snapshot when an application workflow fails.
/// YDDR's incident coordinator copies the active ring window asynchronously.
pub(crate) fn record_application_failure(code: &str, detail: Option<&str>) {
    let code_id = record_public_string(code);
    let detail_id = detail.map(record_public_string).unwrap_or(0);
    let point = RuntimePoint::new(runtime_boundary::ERROR_MAPPING, 1)
        .with_operation_kind(code_id as u32)
        .with_range(detail_id, code.len() as u64)
        .with_value(detail.map_or(0, str::len) as i64);
    record_application_point(point, true);
    record_application_incident(code, detail, IncidentSeverity::ERROR);
}

pub(crate) fn record_application_checkpoint(code: &str) {
    record_application_incident(code, None, IncidentSeverity::INFO);
}

pub(crate) fn record_application_stage(stage: u16, value: i64, with_stack: bool) {
    let point = RuntimePoint::new(runtime_boundary::APPLICATION_REQUEST, stage).with_value(value);
    let recorder = product_recorder();
    let context = recorder.new_operation_context();
    if with_stack {
        let _ = recorder.instant_with_stack(EventPriority::Critical, context, point, value);
    } else {
        let _ = recorder.instant_with_result(EventPriority::Critical, context, point, value);
    }
}

const MATRIX_ACTION: u16 = 100;
const ENDPOINT_ACTION: u16 = 101;
const SESSION_ACTION: u16 = 102;
const SESSION_META_ACTION: u16 = 103;
const OBJECT_ENDPOINT: u32 = 1;
const OBJECT_SESSION: u32 = 2;

pub(crate) fn record_matrix_snapshot(runtime: &NetworkRuntime, phase: u16) {
    let snapshot: MatrixDiagnosticSnapshot = runtime.matrix_diagnostic_snapshot();
    let mut marker = RuntimePoint::new(runtime_boundary::APPLICATION_REQUEST, MATRIX_ACTION)
        .with_operation_kind(phase as u32)
        .with_range(
            snapshot.endpoints.len() as u64,
            snapshot.sessions.len() as u64,
        );
    marker.value = phase as i64;
    record_application_point(marker, false);

    for (index, endpoint) in snapshot.endpoints.into_iter().enumerate() {
        let endpoint_name_id = record_public_string(endpoint.key.as_str());
        let (phase_code, phase_id) = endpoint_phase(endpoint.phase);
        let point = RuntimePoint::new(runtime_boundary::APPLICATION_REQUEST, ENDPOINT_ACTION)
            .with_operation_kind(OBJECT_ENDPOINT)
            .with_lane(phase)
            .with_flags(phase_code)
            .with_size_bytes(endpoint_name_id)
            .with_range(phase_id, endpoint.sessions.len() as u64)
            .with_value(index as i64);
        record_application_point(point, false);
    }

    for session in snapshot.sessions {
        let endpoint_name_id = record_public_string(session.endpoint.as_str());
        let (phase_code, phase_generation) = session_phase(session.phase);
        let binding_generation = session
            .binding
            .map(|binding| binding.generation.get())
            .unwrap_or(0);
        let wire_session_id = session
            .binding
            .map(|binding| binding.wire_session_id)
            .unwrap_or(0);
        let point = RuntimePoint::new(runtime_boundary::APPLICATION_REQUEST, SESSION_ACTION)
            .with_operation_kind(OBJECT_SESSION)
            .with_lane(phase)
            .with_flags(phase_code)
            .with_size_bytes(endpoint_name_id)
            .with_range(session.id.get(), binding_generation)
            .with_value(wire_session_id as i64);
        record_application_point(point, false);

        let meta_flags = (u32::from(matches!(
            session.desired,
            network_core::client::DesiredState::Open
        )) << 16)
            | (u32::from(matches!(
                session.reconnect,
                network_core::client::ReconnectPolicy::Auto
            )) << 17)
            | phase_code;
        let meta = RuntimePoint::new(runtime_boundary::APPLICATION_REQUEST, SESSION_META_ACTION)
            .with_operation_kind(phase_generation as u32)
            .with_lane(phase)
            .with_flags(meta_flags)
            .with_range(session.revision.get(), binding_generation)
            .with_value(session.id.get() as i64);
        record_application_point(meta, false);
    }
}

fn record_application_point(point: RuntimePoint, with_stack: bool) {
    let recorder = product_recorder();
    let context = recorder.new_operation_context();
    if with_stack {
        let _ = recorder.instant_with_stack(EventPriority::Critical, context, point, point.value);
    } else {
        let _ = recorder.instant_with_result(EventPriority::Critical, context, point, point.value);
    }
}

fn record_public_string(value: &str) -> u64 {
    let Some(lease) = diagnostic_hub().try_enter() else {
        return 0;
    };
    let id = lease.next_dictionary_id();
    let Ok(record) = DictionaryRecord::public_string(id, value) else {
        return 0;
    };
    if matches!(
        lease.record_dictionary(EventPriority::Critical, record),
        yddr::RecordOutcome::Queued { .. }
    ) {
        id
    } else {
        0
    }
}

fn endpoint_phase(phase: network_core::client::EndpointPhase) -> (u32, u64) {
    match phase {
        network_core::client::EndpointPhase::Offline => (0, 0),
        network_core::client::EndpointPhase::Connecting(attempt) => (1, attempt.get()),
        network_core::client::EndpointPhase::Online(generation) => (2, generation.get()),
        network_core::client::EndpointPhase::OneShotReconnecting(attempt) => (3, attempt.get()),
        network_core::client::EndpointPhase::AutoReconnecting(attempt) => (4, attempt.get()),
        network_core::client::EndpointPhase::Closing => (5, 0),
    }
}

fn session_phase(phase: network_core::client::SessionPhase) -> (u32, u64) {
    match phase {
        network_core::client::SessionPhase::Detached => (0, 0),
        network_core::client::SessionPhase::WaitingConnection => (1, 0),
        network_core::client::SessionPhase::Authenticating(generation) => (2, generation.get()),
        network_core::client::SessionPhase::Opening(generation) => (3, generation.get()),
        network_core::client::SessionPhase::Describing(generation) => (4, generation.get()),
        network_core::client::SessionPhase::Ready(generation) => (5, generation.get()),
        network_core::client::SessionPhase::RetryWaiting => (6, 0),
        network_core::client::SessionPhase::Closing => (7, 0),
        network_core::client::SessionPhase::Terminal => (8, 0),
    }
}

fn record_application_incident(code: &str, detail: Option<&str>, severity: IncidentSeverity) {
    let trigger_code = code.bytes().fold(0u64, |value, byte| {
        value.wrapping_mul(131).wrapping_add(byte as u64)
    });
    let _ = product_recorder().incident(
        DiagnosticContext::new(),
        IncidentEvent::new(incident_kind::SYSTEM_ERROR, severity, trigger_code),
        detail.map_or(0, |value| value.len() as i64),
    );
}

fn runtime() -> Result<&'static DiagnosticsRuntime, String> {
    DIAGNOSTICS
        .get()
        .ok_or_else(|| "tauri-client YDDR framework is not installed".to_string())
}

fn snapshot(runtime: &DiagnosticsRuntime) -> DiagnosticControlSnapshot {
    let status = runtime.manager.status();
    let cleanup_required = runtime.manager.cleanup_required();
    let shutting_down = status.shutdown_requested;
    let state = match status.state {
        DiagnosticState::Stopped => DiagnosticControlState::Stopped,
        DiagnosticState::Starting => DiagnosticControlState::Starting,
        DiagnosticState::Running => DiagnosticControlState::Running,
        DiagnosticState::Stopping => DiagnosticControlState::Stopping,
        DiagnosticState::Failed => DiagnosticControlState::Failed,
    };
    let (can_start, can_stop, busy) = control_flags(status.state, cleanup_required, shutting_down);

    DiagnosticControlSnapshot {
        state,
        started_at_unix_ms: status
            .session
            .as_ref()
            .map(|session| session.started_utc_unix_ns.div_euclid(1_000_000)),
        session_directory: status
            .session
            .as_ref()
            .map(|session| session.directory.to_string_lossy().into_owned()),
        log_root: runtime.log_root.to_string_lossy().into_owned(),
        failure_message: status.failure.map(|failure| failure.to_string()),
        can_start,
        can_stop,
        busy,
        cleanup_required,
    }
}

fn control_flags(
    state: DiagnosticState,
    cleanup_required: bool,
    shutting_down: bool,
) -> (bool, bool, bool) {
    let can_start = !shutting_down
        && matches!(state, DiagnosticState::Stopped | DiagnosticState::Failed)
        && !cleanup_required;
    let can_stop = !shutting_down
        && (state == DiagnosticState::Running
            || (state == DiagnosticState::Failed && cleanup_required));
    let busy = matches!(state, DiagnosticState::Starting | DiagnosticState::Stopping);
    (can_start, can_stop, busy)
}

#[cfg(test)]
mod tests {
    use yddr::DiagnosticState;

    use super::DiagnosticControlState;
    use super::control_flags;

    #[test]
    fn control_state_names_are_stable_for_the_frontend_contract() {
        assert_eq!(DiagnosticControlState::Stopped.as_str(), "stopped");
        assert_eq!(DiagnosticControlState::Starting.as_str(), "starting");
        assert_eq!(DiagnosticControlState::Running.as_str(), "running");
        assert_eq!(DiagnosticControlState::Stopping.as_str(), "stopping");
        assert_eq!(DiagnosticControlState::Failed.as_str(), "failed");
    }

    #[test]
    fn failed_session_exposes_exactly_the_valid_recovery_action() {
        assert_eq!(
            control_flags(DiagnosticState::Failed, false, false),
            (true, false, false)
        );
        assert_eq!(
            control_flags(DiagnosticState::Failed, true, false),
            (false, true, false)
        );
        assert_eq!(
            control_flags(DiagnosticState::Running, false, false),
            (false, true, false)
        );
        assert_eq!(
            control_flags(DiagnosticState::Starting, false, false),
            (false, false, true)
        );
        assert_eq!(
            control_flags(DiagnosticState::Stopped, false, true),
            (false, false, false)
        );
    }
}
