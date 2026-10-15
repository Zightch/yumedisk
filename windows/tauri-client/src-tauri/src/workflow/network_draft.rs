use crate::api_error::ApiError;
use crate::network::draft_flow;
use crate::state::client_state::ClientState;

use super::network_runtime;

pub fn add_network_draft_item(
    state: &ClientState,
    request: draft_flow::AddNetworkDraftItemRequest,
) -> Result<draft_flow::NetworkCreateDraftSnapshot, ApiError> {
    {
        let mut disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        network_runtime::sync_runtime_state(
            &state.backend,
            disk_catalog.runtime_store_mut(),
            &state.network_client,
        );
    }

    let preflight = {
        let disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        draft_flow::validate_network_draft_item(
            disk_catalog.runtime_store(),
            &state.network_client,
            &request,
        )
    };
    let prepared = preflight
        .and_then(|()| draft_flow::prepare_network_draft_item(&state.network_client, request))?;

    let disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    draft_flow::commit_prepared_network_draft_item(
        disk_catalog.runtime_store(),
        &state.network_client,
        prepared,
    )
}

pub fn submit_network_draft(
    state: &ClientState,
    request: draft_flow::SubmitNetworkDraftRequest,
) -> Result<draft_flow::NetworkDraftSubmissionSnapshot, ApiError> {
    {
        let mut disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        network_runtime::sync_runtime_state(
            &state.backend,
            disk_catalog.runtime_store_mut(),
            &state.network_client,
        );
    }

    let item_errors = {
        let disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        draft_flow::collect_network_draft_item_errors(
            disk_catalog.runtime_store(),
            &state.network_client,
            &request.draft_id,
        )
    }?;
    if !item_errors.is_empty() {
        return Ok(draft_flow::NetworkDraftSubmissionSnapshot {
            committed: false,
            connection_error: None,
            item_errors,
        });
    }

    let prepared = draft_flow::prepare_network_draft_submission(&state.network_client, request)?;
    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    draft_flow::commit_prepared_network_draft_submission(
        &state.backend,
        disk_catalog.runtime_store_mut(),
        &state.network_client,
        prepared,
    )
}
