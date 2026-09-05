use std::sync::Mutex;

use backend_rust::BackendContext;

use crate::api_error::ApiError;
use crate::network::draft_flow;
use crate::state::client_state::ClientState;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;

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
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    request: draft_flow::SubmitNetworkDraftRequest,
) -> Result<(), ApiError> {
    network_runtime::sync_runtime_state(backend, runtime_store, network_client_mutex);
    draft_flow::submit_network_draft(backend, runtime_store, network_client_mutex, request)?;
    Ok(())
}
