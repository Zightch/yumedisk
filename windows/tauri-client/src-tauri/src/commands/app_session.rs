use std::collections::BTreeMap;

use serde::Deserialize;
use serde::Serialize;
use tauri::{AppHandle, State};

use crate::api_error::ApiError;
use crate::backend::app_session_service;
use crate::browser_import_preview;
use crate::state::client_state::ClientState;

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct AppSessionSnapshotDto {
    pub ready: bool,
    pub state_text: String,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct RestoreClientStateSnapshotDto {
    pub undecided_network_server_addrs: Vec<String>,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct PersistNetworkServerTlsDecisionsRequestDto {
    pub decisions: BTreeMap<String, bool>,
}

#[tauri::command]
pub fn restore_client_state(
    state: State<'_, ClientState>,
) -> Result<RestoreClientStateSnapshotDto, ApiError> {
    let snapshot = app_session_service::restore_client_state(&state)?;
    Ok(RestoreClientStateSnapshotDto {
        undecided_network_server_addrs: snapshot.undecided_network_server_addrs,
    })
}

#[tauri::command]
pub fn open_app_session(state: State<'_, ClientState>) -> Result<AppSessionSnapshotDto, ApiError> {
    let session = app_session_service::open_app_session(&state)?;

    Ok(AppSessionSnapshotDto {
        ready: session.ready,
        state_text: session.state_text,
    })
}

#[tauri::command]
pub fn persist_network_server_tls_decisions(
    state: State<'_, ClientState>,
    request: PersistNetworkServerTlsDecisionsRequestDto,
) -> Result<(), ApiError> {
    app_session_service::persist_network_server_tls_decisions(&state, request.decisions)
}

#[tauri::command]
pub fn notify_app_session_ready(
    app: AppHandle,
    state: State<'_, ClientState>,
) -> Result<(), ApiError> {
    state.mark_app_session_ready();
    browser_import_preview::emit_visible_preview_stack_if_needed(&app, &state);
    Ok(())
}
