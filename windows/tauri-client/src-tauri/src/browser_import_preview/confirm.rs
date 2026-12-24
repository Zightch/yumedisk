//! Confirmation of a staged browser import preview.

use super::presentation::emit_browser_import_preview_stack_changed;
use super::presentation::publish_preview_update;
use super::support::client_state_missing_error;
use super::support::map_confirm_selection_error;
use crate::api_error::ApiError;
use crate::disk;
use crate::disk::NewNetworkRuntimeSpec;
use crate::network::handover;
use crate::network::handover::ExistingHandoverSession;
use crate::network::handover::HandoverError;
use crate::network::lock_network_client;
use crate::network::recovery;
use crate::network::uniqueness;
use crate::state::browser_import_preview::BrowserImportPreviewPreparedSelection;
use crate::state::browser_import_preview::BrowserImportPreviewStackSnapshot;
use crate::state::client_state::ClientState;
use network_core::ServerUrl;
use tauri::AppHandle;
use tauri::Emitter;
use tauri::Manager;

pub fn confirm_preview(
    app: &AppHandle,
    preview_id: u64,
) -> Result<BrowserImportPreviewStackSnapshot, ApiError> {
    let state = app
        .try_state::<ClientState>()
        .ok_or_else(client_state_missing_error)?;
    let selection = {
        let preview_state = state
            .browser_import_preview
            .lock()
            .expect("browser import preview mutex should not be poisoned");
        preview_state
            .select_top_for_confirm(preview_id)
            .map_err(map_confirm_selection_error)?
    };

    if let Err(error) = submit_confirmed_preview(&state, &selection) {
        let snapshot = {
            let mut preview_state = state
                .browser_import_preview
                .lock()
                .expect("browser import preview mutex should not be poisoned");
            let _ = preview_state.set_error_text(preview_id, Some(error.message.clone()));
            preview_state.snapshot()
        };
        emit_browser_import_preview_stack_changed(app, &snapshot);
        return Err(error);
    }

    let update = {
        let mut preview_state = state
            .browser_import_preview
            .lock()
            .expect("browser import preview mutex should not be poisoned");
        preview_state
            .finish_confirm_success(preview_id)
            .map_err(map_confirm_selection_error)?
    };

    let snapshot = update.snapshot.clone();
    publish_preview_update(app, update);
    let _ = app.emit(recovery::RUNTIME_DISKS_CHANGED_EVENT, ());
    Ok(snapshot)
}

fn submit_confirmed_preview(
    state: &ClientState,
    selection: &BrowserImportPreviewPreparedSelection,
) -> Result<(), ApiError> {
    let server_url = ServerUrl::parse(&selection.server_url)
        .map_err(|_| ApiError::new("network-auth-failed", "服务器 URL 无效", None))?;
    let existing = ExistingHandoverSession {
        logical_session_id: selection.logical_session_id,
        session: selection.session.clone(),
        metadata: selection.metadata,
        compact: selection.compact.clone(),
    };
    let prepared = handover::reuse_or_rebuild_for_handover(
        &state.network_client,
        &server_url,
        &selection.remote_disk_id,
        &selection.claim_code,
        false,
        existing,
    )
    .map_err(map_handover_error)?;
    let key = prepared.key.clone();

    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    disk::reconcile_locked(state, &mut disk_catalog);
    let runtime_store = disk_catalog.runtime_store_mut();

    let uniqueness_result = {
        let network_client = lock_network_client(&state.network_client);
        uniqueness::ensure_unique_network_disk(
            runtime_store,
            &network_client,
            &key,
            &prepared.metadata.backend_id,
            None,
        )
    };
    if let Err(error) = uniqueness_result {
        prepared.close_if_created();
        return Err(error);
    }

    let spec = NewNetworkRuntimeSpec {
        disk_name: selection.display_name.clone(),
        server_url: selection.server_url.clone(),
        remote_disk_id: selection.remote_disk_id.clone(),
        auth_material: selection.claim_code.clone(),
        metadata: prepared.metadata,
    };
    if let Err(error) = disk::commit_network_runtimes(&state.backend, runtime_store, vec![spec]) {
        prepared.close_if_created();
        return Err(error);
    }

    let mut network_client = lock_network_client(&state.network_client);
    network_client.insert_opened_session(prepared.into_opened());
    Ok(())
}

fn map_handover_error(error: HandoverError) -> ApiError {
    match error {
        HandoverError::Open(error) => ApiError::new(
            "network-auth-failed",
            "认证或会话打开失败",
            Some(error.to_string()),
        ),
        HandoverError::Unusable(error) => ApiError::new(
            "network-session-unavailable",
            "网络连接或会话已经失效",
            Some(error.to_string()),
        ),
    }
}
