use crate::api_error::ApiError;
use crate::network::draft_flow;
use crate::state::client_state::ClientState;

use super::network_recovery;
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

    let server_url = {
        let network_client = state
            .network_client
            .lock()
            .expect("network client mutex should not be poisoned");
        network_client
            .draft(&request.draft_id)
            .map(|draft| draft.server_url.clone())
    };
    if let Some(server_url) = server_url {
        network_recovery::request_invalid_network_disks_for_endpoint(state, &server_url);
    }

    let prepared = draft_flow::prepare_network_draft_item(&state.network_client, request)?;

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
) -> Result<(), ApiError> {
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

    {
        let disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        draft_flow::validate_network_draft_submission(
            disk_catalog.runtime_store(),
            &state.network_client,
            &request.draft_id,
        )?;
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
