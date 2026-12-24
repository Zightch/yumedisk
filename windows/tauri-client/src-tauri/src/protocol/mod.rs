//! `yumedisk://` URI parsing and dispatch.

mod parse;
mod types;

#[cfg(test)]
mod tests;

use crate::browser_import_preview;
use crate::state::client_state::ClientState;
use crate::network::recovery;
use tauri::AppHandle;
use tauri::Emitter;
use tauri::Manager;

pub use self::parse::parse_protocol_action;
pub use self::parse::parse_protocol_uri;
pub use self::types::ProtocolAction;
pub use self::types::ProtocolError;

pub fn handle_protocol_activation(app: AppHandle, protocol_uri: String) {
    match parse_protocol_action(&protocol_uri) {
        Ok(ProtocolAction::RetryInvalidNetworkDisks) => {
            let Some(state) = app.try_state::<ClientState>() else {
                return;
            };
            let _ = recovery::request_retry_invalid_network_disks(&app, &state);
            return;
        }
        Ok(ProtocolAction::StartDiagnostics) => {
            #[cfg(target_os = "windows")]
            {
                match crate::diagnostics::start() {
                    Ok(_) => {
                        let _ = app.emit(crate::diagnostics::STATUS_CHANGED_EVENT, ());
                    }
                    Err(error) => {
                        eprintln!("diagnostics_start_from_protocol_failed: {error}");
                        let _ = app.emit(crate::diagnostics::STATUS_CHANGED_EVENT, ());
                    }
                }
            }
            return;
        }
        Ok(ProtocolAction::StopDiagnostics) => {
            #[cfg(target_os = "windows")]
            {
                match crate::diagnostics::stop() {
                    Ok(_) => {
                        let _ = app.emit(crate::diagnostics::STATUS_CHANGED_EVENT, ());
                    }
                    Err(error) => {
                        eprintln!("diagnostics_stop_from_protocol_failed: {error}");
                        let _ = app.emit(crate::diagnostics::STATUS_CHANGED_EVENT, ());
                    }
                }
            }
            return;
        }
        Ok(ProtocolAction::ImportNetworkDisk) => {}
        Err(error) => {
            log_protocol_error(&error);
            return;
        }
    }

    let route = match parse_protocol_uri(&protocol_uri) {
        Ok(route) => route,
        Err(error) => {
            log_protocol_error(&error);
            return;
        }
    };
    browser_import_preview::accept_import_activation(app, route.entry_url);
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
