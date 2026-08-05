mod resource;

use std::fs;
use std::sync::Arc;

use yddr::DiagnosticManagerConfig;
use yddr::DiagnosticProvider;
use yddr::DiagnosticState;
use yddr::ProcessObserver;
use yddr::WinApiObserver;
use yddr::WinApiObserverState;
use yddr::install_process_session_manager;

const LOG_DIRECTORY_NAME: &str = "log";

pub(crate) fn install() -> Result<(), String> {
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
        DiagnosticManagerConfig::new(&log_root, "tauri-client"),
        providers,
    )
    .map_err(|error| format!("cannot install tauri-client YDDR framework: {error}"))?;
    if manager.status().state != DiagnosticState::Stopped {
        return Err("tauri-client YDDR framework did not remain stopped after install".to_string());
    }
    Ok(())
}
