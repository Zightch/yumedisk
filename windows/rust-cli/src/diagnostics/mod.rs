mod provider;
mod report;

pub(crate) use yddr_product::NetworkMountDiagnosticSnapshot;
pub(crate) use yddr_product::SnapshotRegistrations;
pub(crate) use yddr_product::record_appkernel_session_broken;
pub(crate) use yddr_product::record_cache_failure;
pub(crate) use yddr_product::record_network_disconnect;
pub(crate) use yddr_product::record_network_io_failure;
pub(crate) use yddr_product::record_remote_session_close;
pub(crate) use yddr_product::record_terminal_drop_decision;
pub(crate) use yddr_product::register_appkernel_budget_probe;
pub(crate) use yddr_product::register_host_snapshot_providers;
pub(crate) use yddr_product::register_network_media_snapshot_providers;

use std::ffi::OsString;
use std::path::Path;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::OnceLock;
use std::time::Duration;

use provider::WinApiSidecarProvider;
use yddr::DiagnosticManagerConfig;
use yddr::DiagnosticProvider;
use yddr::DiagnosticSessionManager;
use yddr::DiagnosticState;
use yddr::DiagnosticStatus;
use yddr::ProcessObserver;
use yddr::ProcessObserverStatus;
use yddr::WinApiObserverStatus;
use yddr::install_process_session_manager;

const WINAPI_DLL_NAME: &str = "yddr-winapi.dll";

static DIAGNOSTICS: OnceLock<DiagnosticsRuntime> = OnceLock::new();

struct DiagnosticsRuntime {
    manager: &'static DiagnosticSessionManager,
    process: Arc<ProcessObserver>,
    winapi: Arc<WinApiSidecarProvider>,
    log_root: PathBuf,
}

pub(crate) struct DiagnosticSnapshot {
    pub(crate) status: DiagnosticStatus,
    pub(crate) log_root: PathBuf,
    pub(crate) winapi_dll: PathBuf,
    pub(crate) process_status: ProcessObserverStatus,
    pub(crate) winapi_status: Result<Option<WinApiObserverStatus>, String>,
}

pub(crate) fn install() -> Result<(), String> {
    if DIAGNOSTICS.get().is_some() {
        return Ok(());
    }
    let executable = std::env::current_exe()
        .map_err(|error| format!("cannot resolve rust-cli executable: {error}"))?;
    let executable_directory = executable
        .parent()
        .ok_or_else(|| format!("rust-cli executable has no parent directory: {executable:?}"))?;
    let log_root = log_root_from_home(resolve_home_directory()?);
    let winapi = Arc::new(WinApiSidecarProvider::new(
        executable_directory.join(WINAPI_DLL_NAME),
    ));
    let process = Arc::new(ProcessObserver::default());
    let providers = vec![
        Arc::clone(&process) as Arc<dyn DiagnosticProvider>,
        Arc::clone(&winapi) as Arc<dyn DiagnosticProvider>,
    ];
    let manager = install_process_session_manager(
        DiagnosticManagerConfig::new(&log_root, "rust-cli")
            /* Same budget as tauri: long stress runs, incident snapshots and a
            slow stop must not exhaust the default 5 second lifecycle window. */
            .with_lifecycle_timeout(Duration::from_secs(60)),
        providers,
    )
    .map_err(|error| format!("cannot install rust-cli diagnostics: {error}"))?;
    DIAGNOSTICS
        .set(DiagnosticsRuntime {
            manager,
            process,
            winapi,
            log_root,
        })
        .map_err(|_| "rust-cli diagnostics were concurrently installed".to_string())
}

pub(crate) fn start() -> Result<Vec<String>, String> {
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
    snapshot_lines(runtime)
}

pub(crate) fn status() -> Result<Vec<String>, String> {
    snapshot_lines(runtime()?)
}

/// Read-only diagnostic summary for non-diagnostic commands such as
/// `test status`. It never starts, stops or reconfigures YDDR.
pub(crate) fn summary() -> Vec<String> {
    match status() {
        Ok(lines) => lines,
        Err(error) => vec![format!("diag state=unavailable reason={error}")],
    }
}

pub(crate) fn stop() -> Result<Vec<String>, String> {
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
    snapshot_lines(runtime)
}

pub(crate) fn shutdown() -> Result<(), String> {
    let Some(runtime) = DIAGNOSTICS.get() else {
        return Ok(());
    };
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
        .ok_or_else(|| "rust-cli diagnostics are not installed".to_string())
}

fn snapshot_lines(runtime: &DiagnosticsRuntime) -> Result<Vec<String>, String> {
    let snapshot = DiagnosticSnapshot {
        status: runtime.manager.status(),
        log_root: runtime.log_root.clone(),
        winapi_dll: runtime.winapi.path().to_path_buf(),
        process_status: runtime.process.status(),
        winapi_status: runtime.winapi.native_status(),
    };
    Ok(report::render(&snapshot))
}

fn resolve_home_directory() -> Result<PathBuf, String> {
    nonempty_environment("USERPROFILE")
        .map(PathBuf::from)
        .or_else(|| {
            let drive = nonempty_environment("HOMEDRIVE")?;
            let path = nonempty_environment("HOMEPATH")?;
            Some(PathBuf::from(drive).join(path))
        })
        .or_else(|| nonempty_environment("HOME").map(PathBuf::from))
        .ok_or_else(|| "cannot resolve the user home directory for YDDR logs".to_string())
}

fn nonempty_environment(name: &str) -> Option<OsString> {
    std::env::var_os(name).filter(|value| !value.is_empty())
}

fn log_root_from_home(home: impl AsRef<Path>) -> PathBuf {
    home.as_ref().join(".yumedisk").join("log")
}

#[cfg(test)]
mod tests {
    use std::path::Path;

    use super::log_root_from_home;

    #[test]
    fn log_root_is_fixed_below_the_user_home() {
        assert_eq!(
            log_root_from_home(Path::new("C:\\Users\\0")),
            Path::new("C:\\Users\\0").join(".yumedisk").join("log")
        );
    }
}
