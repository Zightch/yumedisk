mod resource;

use std::fs;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::OnceLock;
use std::sync::TryLockError;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::time::Duration;

use yddr::DiagnosticManagerConfig;
use yddr::DiagnosticProvider;
use yddr::DiagnosticSessionManager;
use yddr::DiagnosticState;
use yddr::ProcessObserver;
use yddr::WinApiObserver;
use yddr::WinApiObserverState;
use yddr::install_process_session_manager;
use yddr_product::NetworkMountDiagnosticSnapshot;
use yddr_product::SnapshotRegistrations;

use crate::state::client_state::ClientState;

const LOG_DIRECTORY_NAME: &str = "log";
pub(crate) const STATUS_CHANGED_EVENT: &str = "diagnostic-status-changed";

static DIAGNOSTICS: OnceLock<DiagnosticsRuntime> = OnceLock::new();

struct DiagnosticsRuntime {
    manager: &'static DiagnosticSessionManager,
    log_root: PathBuf,
    product_registrations: Mutex<Option<SnapshotRegistrations>>,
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
            product_registrations: Mutex::new(None),
            shutdown_started: AtomicBool::new(false),
        })
        .map_err(|_| "tauri-client YDDR framework was concurrently installed".to_string())
}

pub(crate) fn register_client_state(state: &ClientState) -> Result<(), String> {
    let runtime = runtime()?;
    let disk_catalog = Arc::downgrade(&state.disk_catalog);
    let network_client = Arc::downgrade(&state.network_client);
    let registrations = yddr_product::register_host_snapshot_providers(
        state.backend.diagnostic_handle(),
        move || {
            let disk_catalog = disk_catalog.upgrade()?;
            let disk_catalog = match disk_catalog.try_lock() {
                Ok(state) => state,
                Err(TryLockError::WouldBlock) => return None,
                Err(TryLockError::Poisoned(error)) => error.into_inner(),
            };
            let mounted_disk_count = disk_catalog
                .runtime_store()
                .runtimes()
                .filter(|runtime| runtime.is_network() && runtime.mounted_target_id().is_some())
                .count();
            let cached_disk_count = disk_catalog
                .runtime_store()
                .runtimes()
                .filter(|runtime| {
                    runtime.is_network()
                        && runtime.mounted_target_id().is_some()
                        && runtime.network_cache_enabled() == Some(true)
                })
                .count();
            drop(disk_catalog);

            let network_client = network_client.upgrade()?;
            let network_client = match network_client.try_lock() {
                Ok(state) => state,
                Err(TryLockError::WouldBlock) => return None,
                Err(TryLockError::Poisoned(error)) => error.into_inner(),
            };
            let network = network_client.try_diagnostic_snapshot()?;

            Some(NetworkMountDiagnosticSnapshot {
                connection_count: saturating_u32(network.connection_count),
                connected_connection_count: saturating_u32(network.connected_connection_count),
                mounted_disk_count: saturating_u32(mounted_disk_count),
                cached_disk_count: saturating_u32(cached_disk_count),
                terminal_session_count: saturating_u32(network.terminal_session_count),
                pending_cleanup_count: saturating_u32(network.pending_cleanup_count),
                pending_data_changed_count: saturating_u32(network.pending_data_changed_count),
            })
        },
    );

    let mut current = runtime
        .product_registrations
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    if current.is_some() {
        return Err("tauri-client YDDR product sources are already registered".to_string());
    }
    *current = Some(registrations);
    Ok(())
}

pub(crate) fn record_application_startup() {
    yddr_product::record_application_action(yddr_product::application_action::STARTUP);
}

pub(crate) fn query_status() -> Result<DiagnosticControlSnapshot, String> {
    Ok(snapshot(runtime()?))
}

pub(crate) fn start() -> Result<DiagnosticControlSnapshot, String> {
    let runtime = runtime()?;
    let was_running = runtime.manager.status().state == DiagnosticState::Running;
    runtime
        .manager
        .start()
        .map_err(|error| format!("cannot start diagnostics: {error}"))?;
    if !was_running {
        yddr_product::record_diagnostics_session_action(
            yddr_product::diagnostics_session_action::START,
        );
    }
    Ok(snapshot(runtime))
}

pub(crate) fn stop() -> Result<DiagnosticControlSnapshot, String> {
    let runtime = runtime()?;
    if runtime.manager.status().state == DiagnosticState::Running {
        yddr_product::record_diagnostics_session_action(
            yddr_product::diagnostics_session_action::STOP,
        );
    }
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

    yddr_product::record_application_action(yddr_product::application_action::SHUTDOWN);
    if runtime.manager.status().state == DiagnosticState::Running {
        yddr_product::record_diagnostics_session_action(
            yddr_product::diagnostics_session_action::STOP,
        );
    }
    runtime
        .manager
        .shutdown()
        .map(|_| ())
        .map_err(|error| format!("cannot shut down diagnostics: {error}"))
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

fn saturating_u32(value: usize) -> u32 {
    u32::try_from(value).unwrap_or(u32::MAX)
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
