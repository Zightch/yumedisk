use serde::Deserialize;
use tauri::{AppHandle, State};

use crate::api_error::ApiError;
use crate::browser_import_preview;
use crate::state::browser_import_preview::BrowserImportPreviewStackSnapshot;
use crate::state::client_state::ClientState;

#[derive(Debug, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct DismissBrowserImportPreviewRequest {
    pub preview_id: u64,
}

#[derive(Debug, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct ConfirmBrowserImportPreviewRequest {
    pub preview_id: u64,
}

#[tauri::command]
pub fn query_browser_import_preview_stack(
    state: State<'_, ClientState>,
) -> BrowserImportPreviewStackSnapshot {
    state.visible_browser_import_preview_stack()
}

#[tauri::command]
pub fn dismiss_browser_import_preview(
    request: DismissBrowserImportPreviewRequest,
    app: AppHandle,
) -> Result<BrowserImportPreviewStackSnapshot, ApiError> {
    browser_import_preview::dismiss_preview(&app, request.preview_id)
}

#[tauri::command]
pub fn confirm_browser_import_preview(
    request: ConfirmBrowserImportPreviewRequest,
    app: AppHandle,
) -> Result<BrowserImportPreviewStackSnapshot, ApiError> {
    browser_import_preview::confirm_preview(&app, request.preview_id)
}
