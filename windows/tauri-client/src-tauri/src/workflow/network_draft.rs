use crate::api_error::ApiError;
use crate::network::draft_flow;
use crate::state::client_state::ClientState;

use super::network_runtime;

pub fn add_network_draft_item(
    state: &ClientState,
    request: draft_flow::AddNetworkDraftItemRequest,
) -> Result<draft_flow::NetworkCreateDraftSnapshot, ApiError> {
    crate::diagnostics::record_matrix_snapshot(
        &state
            .network_client
            .lock()
            .expect("network client mutex should not be poisoned")
            .runtime(),
        1,
    );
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
    let prepared = match preflight
        .and_then(|()| draft_flow::prepare_network_draft_item(&state.network_client, request))
    {
        Ok(prepared) => prepared,
        Err(error) => {
            let runtime = state
                .network_client
                .lock()
                .expect("network client mutex should not be poisoned")
                .runtime();
            crate::diagnostics::record_matrix_snapshot(&runtime, 2);
            crate::diagnostics::record_application_stage(12, error.code.len() as i64, true);
            crate::diagnostics::record_application_failure(&error.code, error.detail.as_deref());
            return Err(error);
        }
    };

    let disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    let result = draft_flow::commit_prepared_network_draft_item(
        disk_catalog.runtime_store(),
        &state.network_client,
        prepared,
    );
    crate::diagnostics::record_matrix_snapshot(
        &state
            .network_client
            .lock()
            .expect("network client mutex should not be poisoned")
            .runtime(),
        2,
    );
    if result.is_ok() {
        crate::diagnostics::record_application_checkpoint("network-draft-item-added");
    } else if let Err(error) = &result {
        crate::diagnostics::record_application_failure(&error.code, error.detail.as_deref());
    }
    result
}

pub fn submit_network_draft(
    state: &ClientState,
    request: draft_flow::SubmitNetworkDraftRequest,
) -> Result<draft_flow::NetworkDraftSubmissionSnapshot, ApiError> {
    crate::diagnostics::record_matrix_snapshot(
        &state
            .network_client
            .lock()
            .expect("network client mutex should not be poisoned")
            .runtime(),
        3,
    );
    crate::diagnostics::record_application_stage(1, 0, false);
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
    };
    let item_errors = match item_errors {
        Ok(item_errors) => item_errors,
        Err(error) => {
            let runtime = state
                .network_client
                .lock()
                .expect("network client mutex should not be poisoned")
                .runtime();
            crate::diagnostics::record_matrix_snapshot(&runtime, 4);
            crate::diagnostics::record_application_stage(12, error.code.len() as i64, true);
            crate::diagnostics::record_application_failure(&error.code, error.detail.as_deref());
            return Err(error);
        }
    };
    if !item_errors.is_empty() {
        let runtime = state
            .network_client
            .lock()
            .expect("network client mutex should not be poisoned")
            .runtime();
        crate::diagnostics::record_matrix_snapshot(&runtime, 4);
        crate::diagnostics::record_application_stage(3, item_errors.len() as i64, true);
        return Ok(draft_flow::NetworkDraftSubmissionSnapshot {
            committed: false,
            connection_error: None,
            item_errors,
        });
    }
    let prepared =
        match draft_flow::prepare_network_draft_submission(&state.network_client, request) {
            Ok(prepared) => prepared,
            Err(error) => {
                let runtime = state
                    .network_client
                    .lock()
                    .expect("network client mutex should not be poisoned")
                    .runtime();
                crate::diagnostics::record_matrix_snapshot(&runtime, 4);
                crate::diagnostics::record_application_stage(12, error.code.len() as i64, true);
                crate::diagnostics::record_application_failure(
                    &error.code,
                    error.detail.as_deref(),
                );
                return Err(error);
            }
        };
    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    crate::diagnostics::record_application_stage(2, 0, false);
    let result = draft_flow::commit_prepared_network_draft_submission(
        &state.backend,
        disk_catalog.runtime_store_mut(),
        &state.network_client,
        prepared,
    );
    if let Err(error) = &result {
        crate::diagnostics::record_matrix_snapshot(
            &state
                .network_client
                .lock()
                .expect("network client mutex should not be poisoned")
                .runtime(),
            4,
        );
        crate::diagnostics::record_application_stage(3, error.code.len() as i64, true);
        crate::diagnostics::record_application_failure(&error.code, error.detail.as_deref());
    } else {
        let runtime = state
            .network_client
            .lock()
            .expect("network client mutex should not be poisoned")
            .runtime();
        crate::diagnostics::record_matrix_snapshot(&runtime, 5);
        crate::diagnostics::record_application_stage(4, 0, false);
    }
    result
}
