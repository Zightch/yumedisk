//! Time, error mapping and protocol logging helpers.

use crate::api_error::ApiError;
use crate::state::browser_import_preview::ConfirmBrowserImportPreviewError;
use crate::state::browser_import_preview::DismissBrowserImportPreviewError;
use host_runtime::protocol::ProtocolError as EntryPreviewError;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;
pub(super) fn current_time_millis() -> u64 {
    let Ok(duration) = SystemTime::now().duration_since(UNIX_EPOCH) else {
        return 0;
    };
    duration.as_millis().min(u64::MAX as u128) as u64
}

pub(super) fn client_state_missing_error() -> ApiError {
    ApiError::new("client-state-missing", "客户端状态不可用", None)
}

pub(super) fn map_dismiss_error(error: DismissBrowserImportPreviewError) -> ApiError {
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

pub(super) fn map_confirm_selection_error(error: ConfirmBrowserImportPreviewError) -> ApiError {
    match error {
        ConfirmBrowserImportPreviewError::EmptyStack => ApiError::new(
            "browser-import-preview-empty",
            "预览栈为空",
            Some("当前没有可确认的浏览器导入预览".to_string()),
        ),
        ConfirmBrowserImportPreviewError::PreviewNotFound { preview_id } => ApiError::new(
            "browser-import-preview-not-found",
            "预览不存在",
            Some(format!("preview_id={}", preview_id)),
        ),
        ConfirmBrowserImportPreviewError::PreviewNotTop {
            preview_id,
            top_preview_id,
        } => ApiError::new(
            "browser-import-preview-not-top",
            "只能确认当前栈顶预览",
            Some(format!(
                "preview_id={} top_preview_id={}",
                preview_id, top_preview_id
            )),
        ),
        ConfirmBrowserImportPreviewError::PreviewPreparing { preview_id } => ApiError::new(
            "browser-import-preview-preparing",
            "当前预览仍在加载",
            Some(format!("preview_id={}", preview_id)),
        ),
        ConfirmBrowserImportPreviewError::PreviewFailed { preview_id } => ApiError::new(
            "browser-import-preview-failed",
            "当前预览加载失败",
            Some(format!("preview_id={}", preview_id)),
        ),
    }
}

pub(super) fn log_protocol_error(error: &EntryPreviewError) {
    eprintln!(
        "browser_import_preview_error reason=\"{}\" status={} entry=\"{}\"",
        error.reason(),
        error.status_code().unwrap_or_default(),
        error.entry_url().unwrap_or("-"),
    );
}
