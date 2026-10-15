//! Error mapping helpers shared by the draft flow.

use super::*;
use crate::api_error::ApiError;
use network_core::client::NetworkClientError;

pub(super) fn draft_changed_error(draft_id: &str) -> ApiError {
    ApiError::new(
        "network-draft-changed",
        "网络盘草稿已发生变化，请重新提交",
        Some(draft_id.to_string()),
    )
}

pub(super) fn draft_submission_in_progress_error(draft_id: &str) -> ApiError {
    ApiError::new(
        "network-draft-submitting",
        "网络盘草稿正在提交",
        Some(draft_id.to_string()),
    )
}

pub(super) fn map_api_error_snapshot(error: &ApiError) -> NetworkDraftErrorSnapshot {
    NetworkDraftErrorSnapshot {
        code: error.code.clone(),
        message: error.message.clone(),
        detail: error.detail.clone(),
    }
}

pub(super) fn map_network_error_snapshot(error: &NetworkClientError) -> NetworkDraftErrorSnapshot {
    let (code, message) = match error {
        NetworkClientError::UnauthorizedDisk { .. } => ("network-auth-failed", "认证失败"),
        NetworkClientError::OpenRejected => ("network-session-open-failed", "会话打开失败"),
        NetworkClientError::SessionUnavailable => {
            ("network-session-unavailable", "网络连接或会话已经失效")
        }
        NetworkClientError::Transport(_) => ("network-connect-failed", "网络连接失败"),
        NetworkClientError::Protocol(_) => ("network-protocol-failed", "协议处理失败"),
        _ => ("network-session-unavailable", "网络连接或会话已经失效"),
    };
    NetworkDraftErrorSnapshot {
        code: code.to_string(),
        message: message.to_string(),
        detail: Some(error.to_string()),
    }
}

pub(super) fn is_connection_error_code(code: &str) -> bool {
    matches!(
        code,
        "network-connect-failed" | "network-session-unavailable"
    )
}
