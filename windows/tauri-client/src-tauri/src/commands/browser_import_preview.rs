use serde::Deserialize;
use tauri::State;

use crate::api_error::ApiError;
use crate::state::browser_import_preview::{
    BrowserImportPreviewStackSnapshot, DismissBrowserImportPreviewError,
};
use crate::state::client_state::ClientState;

#[derive(Debug, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct DismissBrowserImportPreviewRequest {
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
    state: State<'_, ClientState>,
) -> Result<BrowserImportPreviewStackSnapshot, ApiError> {
    state
        .dismiss_browser_import_preview(request.preview_id)
        .map_err(map_dismiss_error)
}

fn map_dismiss_error(error: DismissBrowserImportPreviewError) -> ApiError {
    match error {
        DismissBrowserImportPreviewError::EmptyStack => ApiError::new(
            "browser-import-preview-empty",
            "预览栈为空",
            Some("当前没有可关闭的浏览器导入预览".to_string()),
        ),
        DismissBrowserImportPreviewError::PreviewNotFound { preview_id } => ApiError::new(
            "browser-import-preview-not-found",
            "预览不存在",
            Some(format!("preview_id={}", preview_id)),
        ),
        DismissBrowserImportPreviewError::PreviewNotTop {
            preview_id,
            top_preview_id,
        } => ApiError::new(
            "browser-import-preview-not-top",
            "只能关闭当前栈顶预览",
            Some(format!(
                "preview_id={} top_preview_id={}",
                preview_id, top_preview_id
            )),
        ),
    }
}
