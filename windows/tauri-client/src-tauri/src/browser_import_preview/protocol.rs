//! `yumedisk://` URI parsing and protocol activation entry points.

use super::dto::ProtocolAction;
use super::dto::ProtocolError;
use super::dto::ProtocolRoute;
use super::prepare::resolve_entry_preview;
use super::presentation::publish_preview_update;
use super::presentation::sync_preview_presentation_if_ready;
use super::support::log_protocol_error;
use crate::commands::window;
use crate::state::client_state::ClientState;
use crate::workflow::network_recovery;
use std::thread;
use tauri::AppHandle;
use tauri::Emitter;
use tauri::Manager;
use url::Url;
const PROTOCOL_SCHEME: &str = "yumedisk";
const IMPORT_NETWORK_DISK_ACTION: &str = "import-network-disk";
const DIAGNOSTICS_ACTION: &str = "diagnostics";
const NETWORK_ACTION: &str = "network";
const RETRY_INVALID_NETWORK_DISKS_ACTION: &str = "retry-invalid-network-disks";

pub fn handle_protocol_activation(app: AppHandle, protocol_uri: String) {
    match parse_protocol_action(&protocol_uri) {
        Ok(ProtocolAction::RetryInvalidNetworkDisks) => {
            let Some(state) = app.try_state::<ClientState>() else {
                return;
            };
            let _ = network_recovery::request_retry_invalid_network_disks(&app, &state);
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
    let Some(state) = app.try_state::<ClientState>() else {
        return;
    };
    let activation_sequence = state.reserve_browser_import_activation_sequence();
    let app_for_worker = app.clone();

    thread::spawn(move || match resolve_entry_preview(&protocol_uri) {
        Ok(preview) => {
            let Some(state) = app_for_worker.try_state::<ClientState>() else {
                return;
            };
            {
                let mut preview_state = state
                    .browser_import_preview
                    .lock()
                    .expect("browser import preview mutex should not be poisoned");
                preview_state.insert_resolved(activation_sequence, preview);
            }

            let app_for_main = app_for_worker.clone();
            let app_for_main_closure = app_for_main.clone();
            let _ = app_for_main.run_on_main_thread(move || {
                let _ = window::request_or_show_main_window(&app_for_main_closure);
                if let Some(update) = sync_preview_presentation_if_ready(&app_for_main_closure) {
                    publish_preview_update(&app_for_main_closure, update);
                }
            });
        }
        Err(error) => log_protocol_error(&error),
    });
}

pub fn handle_startup_action(app: &AppHandle, protocol_uri: &str) {
    handle_protocol_activation(app.clone(), protocol_uri.to_string());
}

pub(super) fn parse_protocol_uri(protocol_uri: &str) -> Result<ProtocolRoute, ProtocolError> {
    let parsed = Url::parse(protocol_uri)
        .map_err(|_| ProtocolError::new("invalid_protocol_uri", None, None))?;
    if parsed.scheme() != PROTOCOL_SCHEME {
        return Err(ProtocolError::new("invalid_protocol_uri", None, None));
    }

    let action = parsed
        .host_str()
        .filter(|value| !value.is_empty())
        .map(ToOwned::to_owned)
        .unwrap_or_else(|| parsed.path().trim_matches('/').to_string());
    if action != IMPORT_NETWORK_DISK_ACTION {
        return Err(ProtocolError::new(
            "unsupported_protocol_action",
            None,
            None,
        ));
    }

    let entry_url = parsed
        .query_pairs()
        .find_map(|(key, value)| (key == "entry").then(|| value.into_owned()))
        .ok_or_else(|| ProtocolError::new("missing_entry", None, None))?;
    let entry_parsed = Url::parse(&entry_url)
        .map_err(|_| ProtocolError::new("invalid_entry_url", None, Some(entry_url.clone())))?;
    match entry_parsed.scheme() {
        "http" | "https" => Ok(ProtocolRoute { entry_url }),
        _ => Err(ProtocolError::new(
            "invalid_entry_url",
            None,
            Some(entry_url),
        )),
    }
}

pub fn parse_protocol_action(protocol_uri: &str) -> Result<ProtocolAction, ProtocolError> {
    let parsed = Url::parse(protocol_uri)
        .map_err(|_| ProtocolError::new("invalid_protocol_uri", None, None))?;
    if parsed.scheme() != PROTOCOL_SCHEME {
        return Err(ProtocolError::new("invalid_protocol_uri", None, None));
    }
    let action = parsed
        .host_str()
        .filter(|value| !value.is_empty())
        .map(ToOwned::to_owned)
        .unwrap_or_else(|| parsed.path().trim_matches('/').to_string());
    match action.as_str() {
        IMPORT_NETWORK_DISK_ACTION => Ok(ProtocolAction::ImportNetworkDisk),
        NETWORK_ACTION => {
            if parsed.host_str() != Some(NETWORK_ACTION) || !parsed.path().is_empty() {
                return Err(ProtocolError::new("invalid_network_action", None, None));
            }
            let mut pairs = parsed.query_pairs();
            let is_exact = pairs.next().is_some_and(|(key, value)| {
                key == "action" && value == RETRY_INVALID_NETWORK_DISKS_ACTION
            }) && pairs.next().is_none();
            if is_exact {
                Ok(ProtocolAction::RetryInvalidNetworkDisks)
            } else {
                Err(ProtocolError::new("invalid_network_action", None, None))
            }
        }
        DIAGNOSTICS_ACTION => match parsed
            .query_pairs()
            .find_map(|(key, value)| (key == "action").then(|| value.into_owned()))
            .as_deref()
        {
            Some("start") => Ok(ProtocolAction::StartDiagnostics),
            Some("stop") => Ok(ProtocolAction::StopDiagnostics),
            _ => Err(ProtocolError::new("invalid_diagnostics_action", None, None)),
        },
        _ => Err(ProtocolError::new(
            "unsupported_protocol_action",
            None,
            None,
        )),
    }
}
