use serde::Deserialize;
use serde::Serialize;
use tauri::AppHandle;
use tauri::State;

use crate::api_error::ApiError;
use crate::network::draft_flow;
use crate::state::client_state::ClientState;
use crate::workflow::network_draft;
use crate::workflow::network_recovery;

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct TestNetworkConnectionRequestDto {
    pub server_url: String,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct CreateNetworkDraftRequestDto {
    pub server_url: String,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct AddNetworkDraftItemRequestDto {
    pub draft_id: String,
    pub disk_name: String,
    pub claim_code: String,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct RemoveNetworkDraftItemRequestDto {
    pub draft_id: String,
    pub remote_disk_id: String,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct SubmitNetworkDraftRequestDto {
    pub draft_id: String,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct DisposeNetworkDraftRequestDto {
    pub draft_id: String,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct NetworkDraftItemDto {
    pub disk_name: String,
    pub server_url: String,
    pub remote_disk_id: String,
    pub capacity_bytes: u64,
    pub read_only: bool,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct NetworkDraftSnapshotDto {
    pub draft_id: String,
    pub server_url: String,
    pub items: Vec<NetworkDraftItemDto>,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct NetworkDraftErrorDto {
    pub code: String,
    pub message: String,
    pub detail: Option<String>,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct NetworkDraftItemErrorDto {
    pub remote_disk_id: String,
    pub error: NetworkDraftErrorDto,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct NetworkDraftSubmissionResultDto {
    pub committed: bool,
    pub connection_error: Option<NetworkDraftErrorDto>,
    pub item_errors: Vec<NetworkDraftItemErrorDto>,
}

#[tauri::command]
pub fn retry_invalid_network_disks(
    app: AppHandle,
    state: State<'_, ClientState>,
) -> network_recovery::RetryInvalidNetworkDisksResponse {
    network_recovery::request_retry_invalid_network_disks(&app, &state)
}

fn map_network_draft_snapshot(
    snapshot: draft_flow::NetworkCreateDraftSnapshot,
) -> NetworkDraftSnapshotDto {
    NetworkDraftSnapshotDto {
        draft_id: snapshot.draft_id,
        server_url: snapshot.server_url,
        items: snapshot
            .items
            .into_iter()
            .map(|item| NetworkDraftItemDto {
                disk_name: item.disk_name,
                server_url: item.server_url,
                remote_disk_id: item.remote_disk_id,
                capacity_bytes: item.capacity_bytes,
                read_only: item.read_only,
            })
            .collect(),
    }
}

#[tauri::command]
pub fn test_network_connection(
    state: State<'_, ClientState>,
    request: TestNetworkConnectionRequestDto,
) -> Result<(), ApiError> {
    draft_flow::test_connection(&state.network_client, &request.server_url)
}

#[tauri::command]
pub fn create_network_draft(
    state: State<'_, ClientState>,
    request: CreateNetworkDraftRequestDto,
) -> Result<NetworkDraftSnapshotDto, ApiError> {
    draft_flow::create_network_draft(
        &state.network_client,
        draft_flow::CreateNetworkDraftRequest {
            server_url: request.server_url,
        },
    )
    .map(map_network_draft_snapshot)
}

#[tauri::command]
pub fn add_network_draft_item(
    state: State<'_, ClientState>,
    request: AddNetworkDraftItemRequestDto,
) -> Result<NetworkDraftSnapshotDto, ApiError> {
    network_draft::add_network_draft_item(
        &state,
        draft_flow::AddNetworkDraftItemRequest {
            draft_id: request.draft_id,
            disk_name: request.disk_name,
            claim_code: request.claim_code,
        },
    )
    .map(map_network_draft_snapshot)
}

#[tauri::command]
pub fn remove_network_draft_item(
    state: State<'_, ClientState>,
    request: RemoveNetworkDraftItemRequestDto,
) -> Result<NetworkDraftSnapshotDto, ApiError> {
    draft_flow::remove_network_draft_item(
        &state.network_client,
        draft_flow::RemoveNetworkDraftItemRequest {
            draft_id: request.draft_id,
            remote_disk_id: request.remote_disk_id,
        },
    )
    .map(map_network_draft_snapshot)
}

#[tauri::command]
pub fn submit_network_draft(
    state: State<'_, ClientState>,
    request: SubmitNetworkDraftRequestDto,
) -> Result<NetworkDraftSubmissionResultDto, ApiError> {
    network_draft::submit_network_draft(
        &state,
        draft_flow::SubmitNetworkDraftRequest {
            draft_id: request.draft_id,
        },
    )
    .map(map_network_draft_submission_result)
}

fn map_network_draft_submission_result(
    result: draft_flow::NetworkDraftSubmissionSnapshot,
) -> NetworkDraftSubmissionResultDto {
    NetworkDraftSubmissionResultDto {
        committed: result.committed,
        connection_error: result.connection_error.map(map_network_draft_error),
        item_errors: result
            .item_errors
            .into_iter()
            .map(|item| NetworkDraftItemErrorDto {
                remote_disk_id: item.remote_disk_id,
                error: map_network_draft_error(item.error),
            })
            .collect(),
    }
}

fn map_network_draft_error(error: draft_flow::NetworkDraftErrorSnapshot) -> NetworkDraftErrorDto {
    NetworkDraftErrorDto {
        code: error.code,
        message: error.message,
        detail: error.detail,
    }
}

#[tauri::command]
pub fn dispose_network_draft(
    state: State<'_, ClientState>,
    request: DisposeNetworkDraftRequestDto,
) -> Result<(), ApiError> {
    draft_flow::dispose_network_draft(
        &state.network_client,
        draft_flow::DisposeNetworkDraftRequest {
            draft_id: request.draft_id,
        },
    )
}
