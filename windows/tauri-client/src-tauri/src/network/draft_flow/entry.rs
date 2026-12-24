//! Stateful draft-flow entries used by Tauri commands.

use crate::api_error::ApiError;
use crate::disk::reconcile_locked;
use crate::state::client_state::ClientState;

use super::AddNetworkDraftItemRequest;
use super::NetworkCreateDraftSnapshot;
use super::NetworkDraftSubmissionSnapshot;
use super::SubmitNetworkDraftRequest;
use super::commit_prepared_network_draft_item;
use super::commit_prepared_network_draft_submission;
use super::prepare_network_draft_item;
use super::prepare_network_draft_submission;
use super::validate_network_draft_item;

pub fn add_network_draft_item(
    state: &ClientState,
    request: AddNetworkDraftItemRequest,
) -> Result<NetworkCreateDraftSnapshot, ApiError> {
    reconcile_disk_state(state);

    let preflight = {
        let disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        validate_network_draft_item(
            disk_catalog.runtime_store(),
            &state.network_client,
            &request,
        )
    };
    let prepared =
        preflight.and_then(|()| prepare_network_draft_item(&state.network_client, request))?;

    let disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    commit_prepared_network_draft_item(
        disk_catalog.runtime_store(),
        &state.network_client,
        prepared,
    )
}

pub fn submit_network_draft(
    state: &ClientState,
    request: SubmitNetworkDraftRequest,
) -> Result<NetworkDraftSubmissionSnapshot, ApiError> {
    reconcile_disk_state(state);

    let item_errors = {
        let disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        super::collect_network_draft_item_errors(
            disk_catalog.runtime_store(),
            &state.network_client,
            &request.draft_id,
        )
    }?;
    if !item_errors.is_empty() {
        return Ok(NetworkDraftSubmissionSnapshot {
            committed: false,
            connection_error: None,
            item_errors,
        });
    }

    let prepared = prepare_network_draft_submission(&state.network_client, request)?;
    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    commit_prepared_network_draft_submission(
        &state.backend,
        disk_catalog.runtime_store_mut(),
        &state.network_client,
        prepared,
    )
}

fn reconcile_disk_state(state: &ClientState) {
    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    reconcile_locked(state, &mut disk_catalog);
}
