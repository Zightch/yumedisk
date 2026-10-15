//! Connection probe plus draft creation and disposal.

use super::super::lock_network_client;
use super::super::session_ops;
use super::super::validation;
use super::errors::draft_submission_in_progress_error;
use super::*;
use crate::api_error::ApiError;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkCreateDraft;
use network_core::client::NetworkClientError;
use std::sync::Mutex;

pub fn test_connection(
    network_client_mutex: &Mutex<NetworkClientState>,
    server_url: &str,
) -> Result<(), ApiError> {
    let server_url = validation::validate_server_url(server_url)?;
    session_ops::test_connection(network_client_mutex, &server_url).map_err(map_connect_error)
}

pub fn create_network_draft(
    network_client_mutex: &Mutex<NetworkClientState>,
    request: CreateNetworkDraftRequest,
) -> Result<NetworkCreateDraftSnapshot, ApiError> {
    let server_url = validation::validate_server_url(&request.server_url)?;
    session_ops::acquire_endpoint(network_client_mutex, &server_url).map_err(map_connect_error)?;
    let mut network_client = lock_network_client(network_client_mutex);
    let draft_id = network_client.allocate_draft_id();
    let draft = NetworkCreateDraft::new(draft_id.clone(), server_url.to_string());
    let snapshot = map_draft_snapshot(&draft);
    network_client.insert_draft(draft);
    Ok(snapshot)
}

pub fn dispose_network_draft(
    network_client_mutex: &Mutex<NetworkClientState>,
    request: DisposeNetworkDraftRequest,
) -> Result<(), ApiError> {
    let draft = {
        let mut network_client = lock_network_client(network_client_mutex);
        if network_client
            .draft(&request.draft_id)
            .is_some_and(NetworkCreateDraft::is_submitting)
        {
            return Err(draft_submission_in_progress_error(&request.draft_id));
        }
        network_client
            .remove_draft(&request.draft_id)
            .ok_or_else(|| validation::draft_not_found_error(&request.draft_id))?
    };

    for item in draft.items.into_values() {
        session_ops::unregister_session(network_client_mutex, item.logical_session_id);
    }
    if let Ok(server_url) = validation::validate_server_url(&draft.server_url) {
        session_ops::release_endpoint_if_idle(network_client_mutex, &server_url);
    }
    Ok(())
}

pub(super) fn map_draft_snapshot(draft: &NetworkCreateDraft) -> NetworkCreateDraftSnapshot {
    NetworkCreateDraftSnapshot {
        draft_id: draft.draft_id.clone(),
        server_url: draft.server_url.clone(),
        items: draft
            .items
            .values()
            .map(|item| NetworkDraftItemSnapshot {
                disk_name: item.disk_name.clone(),
                server_url: item.key.server_url.clone(),
                remote_disk_id: item.key.remote_disk_id.clone(),
                capacity_bytes: item.metadata.disk_size_bytes,
                read_only: item.metadata.read_only,
            })
            .collect(),
    }
}

pub(super) fn map_connect_error(error: NetworkClientError) -> ApiError {
    ApiError::new(
        "network-connect-failed",
        "测试连接失败",
        Some(error.to_string()),
    )
}

pub(super) fn map_auth_error(error: NetworkClientError) -> ApiError {
    let (code, message) = match &error {
        NetworkClientError::UnauthorizedDisk { .. } => ("network-auth-failed", "认证失败"),
        NetworkClientError::OpenRejected | NetworkClientError::InvalidState("session_open") => {
            ("network-session-open-failed", "会话打开失败")
        }
        NetworkClientError::SessionUnavailable => {
            ("network-session-unavailable", "网络连接或会话已经失效")
        }
        NetworkClientError::Transport(_) => ("network-connect-failed", "网络连接失败"),
        NetworkClientError::Protocol(_) => ("network-protocol-failed", "协议处理失败"),
        _ => ("network-auth-failed", "认证失败"),
    };
    ApiError::new(code, message, Some(error.to_string()))
}
