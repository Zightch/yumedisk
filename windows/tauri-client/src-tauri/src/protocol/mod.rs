//! `yumedisk://` URI parsing and dispatch.

use crate::browser_import_preview;
use crate::network::recovery;
use crate::state::client_state::ClientState;
use tauri::AppHandle;
use tauri::Emitter;
use tauri::Manager;

use host_runtime::protocol::{ProtocolAction, ProtocolError, parse_protocol_action};

pub fn handle_protocol_activation(app: AppHandle, protocol_uri: String) {
    match parse_protocol_action(&protocol_uri) {
        Ok(ProtocolAction::RetryInvalidNetworkDisks) => {
            let Some(state) = app.try_state::<ClientState>() else {
                return;
            };
            let _ = recovery::request_retry_invalid_network_disks(&app, &state);
        }
        Ok(action @ (ProtocolAction::StartDiagnostics | ProtocolAction::StopDiagnostics)) => {
            #[cfg(target_os = "windows")]
            {
                let (name, result) = if action == ProtocolAction::StartDiagnostics {
                    ("start", crate::diagnostics::start().map(|_| ()))
                } else {
                    ("stop", crate::diagnostics::stop().map(|_| ()))
                };
                if let Err(error) = result {
                    eprintln!("diagnostics_{name}_from_protocol_failed: {error}");
                }
                let _ = app.emit(crate::diagnostics::STATUS_CHANGED_EVENT, ());
            }
        }
        Ok(ProtocolAction::ImportNetworkDisk { entry_url }) => {
            browser_import_preview::accept_import_activation(app, entry_url)
        }
        Err(error) => {
            log_protocol_error(&error);
        }
    }
}

pub fn handle_startup_action(app: &AppHandle, protocol_uri: &str) {
    handle_protocol_activation(app.clone(), protocol_uri.to_string());
}

fn log_protocol_error(error: &ProtocolError) {
    eprintln!(
        "browser_import_preview_error reason=\"{}\" status={} entry=\"{}\"",
        error.reason(),
        error.status_code().unwrap_or_default(),
        error.entry_url().unwrap_or("-"),
    );
}
