use serde::Serialize;

use crate::api_error::ApiError;
use crate::diagnostics;

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct DiagnosticStatusDto {
    pub state: String,
    pub started_at_unix_ms: Option<i64>,
    pub session_directory: Option<String>,
    pub log_root: String,
    pub failure_message: Option<String>,
    pub can_start: bool,
    pub can_stop: bool,
    pub busy: bool,
    pub cleanup_required: bool,
}

#[tauri::command]
pub fn query_diagnostic_status() -> Result<DiagnosticStatusDto, ApiError> {
    diagnostics::query_status()
        .map(map_status)
        .map_err(map_diagnostic_error)
}

#[tauri::command]
pub async fn start_diagnostics() -> Result<DiagnosticStatusDto, ApiError> {
    run_control(diagnostics::start).await
}

#[tauri::command]
pub async fn stop_diagnostics() -> Result<DiagnosticStatusDto, ApiError> {
    run_control(diagnostics::stop).await
}

async fn run_control(
    operation: fn() -> Result<diagnostics::DiagnosticControlSnapshot, String>,
) -> Result<DiagnosticStatusDto, ApiError> {
    tauri::async_runtime::spawn_blocking(operation)
        .await
        .map_err(|error| {
            ApiError::new(
                "diagnostic-worker-failed",
                "诊断操作未能完成",
                Some(error.to_string()),
            )
        })?
        .map(map_status)
        .map_err(map_diagnostic_error)
}

fn map_status(status: diagnostics::DiagnosticControlSnapshot) -> DiagnosticStatusDto {
    DiagnosticStatusDto {
        state: status.state.as_str().to_string(),
        started_at_unix_ms: status.started_at_unix_ms,
        session_directory: status.session_directory,
        log_root: status.log_root,
        failure_message: status.failure_message,
        can_start: status.can_start,
        can_stop: status.can_stop,
        busy: status.busy,
        cleanup_required: status.cleanup_required,
    }
}

fn map_diagnostic_error(error: String) -> ApiError {
    ApiError::new("diagnostic-control-failed", "诊断操作失败", Some(error))
}
