use serde::Serialize;
use tauri::{AppHandle, Emitter, State};

use crate::api_error::ApiError;
use crate::backend::app_session_service;
use crate::browser_import_preview;
use crate::disk;
use crate::network::recovery;
use crate::state::client_state::ClientState;

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct AppSessionSnapshotDto {
    pub ready: bool,
    pub state_text: String,
}

#[tauri::command]
pub fn restore_client_state(state: State<'_, ClientState>) -> Result<(), ApiError> {
    app_session_service::restore_client_state(&state)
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
pub fn notify_app_session_ready(
    app: AppHandle,
    state: State<'_, ClientState>,
) -> Result<(), ApiError> {
    state.mark_app_session_ready();
    recovery::initialize_after_app_session_ready(&app, &state);
    if disk::run_initial_auto_mount_once(&state) {
        let _ = app.emit(recovery::RUNTIME_DISKS_CHANGED_EVENT, ());
    }
    browser_import_preview::emit_visible_preview_stack_if_needed(&app, &state);
    Ok(())
}
