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

#[tauri::command]
pub fn restore_client_state(state: State<'_, ClientState>) -> Result<(), ApiError> {
    let span = start_application_operation(yddr_product::application_action::RESTORE_STATE);
    let result = app_session_service::restore_client_state(&state);
    finish_api_operation(span, &result);
    result
}

#[tauri::command]
pub fn open_app_session(state: State<'_, ClientState>) -> Result<AppSessionSnapshotDto, ApiError> {
    let span = start_application_operation(yddr_product::application_action::OPEN_BACKEND_SESSION);
    let result =
        app_session_service::open_app_session(&state).map(|session| AppSessionSnapshotDto {
            ready: session.ready,
            state_text: session.state_text,
        });
    finish_api_operation(span, &result);
    result
}

fn start_application_operation(action: u16) -> Option<yddr::ProductSpan> {
    yddr_product::start_operation(
        yddr::EventPriority::Normal,
        yddr::RuntimePoint::new(yddr::runtime_boundary::APPLICATION_REQUEST, action),
        None,
    )
}

fn finish_api_operation<T>(span: Option<yddr::ProductSpan>, result: &Result<T, ApiError>) {
    yddr_product::finish_operation(span, i64::from(result.is_err()));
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
