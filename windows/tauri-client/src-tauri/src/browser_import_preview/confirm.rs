//! Confirmation of a staged browser import preview.

use super::presentation::emit_browser_import_preview_stack_changed;
use super::presentation::publish_preview_update;
use super::support::client_state_missing_error;
use super::support::map_confirm_selection_error;
use crate::api_error::ApiError;
use crate::backend::persistence_service;
use crate::network::lock_network_client;
use crate::network::session_ops;
use crate::network::uniqueness;
use crate::state::browser_import_preview::BrowserImportPreviewPreparedSelection;
use crate::state::browser_import_preview::BrowserImportPreviewStackSnapshot;
use crate::state::client_state::ClientState;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::network_client::NetworkDiskKey;
use crate::state::network_client::OpenedNetworkDiskSession;
use crate::workflow::network_recovery;
use crate::workflow::network_runtime;
use network_core::client::SessionMetadata;
use network_core::config::NetworkRuntimeConfig;
use network_core::config::ServerUrl;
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
    let _ = app.emit(network_recovery::RUNTIME_DISKS_CHANGED_EVENT, ());
    Ok(snapshot)
}

pub(super) fn submit_confirmed_preview(
    state: &ClientState,
    selection: &BrowserImportPreviewPreparedSelection,
) -> Result<(), ApiError> {
    let server_url = ServerUrl::parse(&selection.server_url)
        .map_err(|_| ApiError::new("network-auth-failed", "服务器 URL 无效", None))?;
    let (logical_session_id, session, metadata, rebuilt_session) =
        if selection.session.is_closed() || selection.session.is_terminal() {
            session_ops::unregister_session(&state.network_client, selection.logical_session_id);
            let opened = session_ops::open_session(
                &state.network_client,
                server_url,
                &selection.claim_code,
                NetworkRuntimeConfig {
                    compression_enabled: false,
                },
            )
            .map_err(|error| {
                ApiError::new(
                    "network-auth-failed",
                    "认证或会话打开失败",
                    Some(error.to_string()),
                )
            })?;
            (
                opened.logical_session_id,
                opened.session,
                opened.metadata,
                true,
            )
        } else {
            session_ops::ensure_session_ready(&state.network_client, selection.logical_session_id)
                .map_err(|error| {
                    ApiError::new(
                        "network-session-unavailable",
                        "网络连接或会话已经失效",
                        Some(error.to_string()),
                    )
                })?;
            (
                selection.logical_session_id,
                selection.session.clone(),
                selection.metadata.clone(),
                false,
            )
        };

    let key = NetworkDiskKey::new(
        selection.server_url.clone(),
        selection.remote_disk_id.clone(),
    );
    {
        let mut disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        let runtime_store = disk_catalog.runtime_store_mut();
        network_runtime::sync_runtime_state(&state.backend, runtime_store, &state.network_client);
        let uniqueness_result = {
            let network_client = lock_network_client(&state.network_client);
            uniqueness::ensure_unique_network_key(runtime_store, &network_client, &key, None)
                .and_then(|()| {
                    uniqueness::ensure_unique_network_backend(
                        &network_client,
                        &selection.server_url,
                        &metadata.backend_id,
                        None,
                    )
                })
        };
        if let Err(error) = uniqueness_result {
            if rebuilt_session {
                session_ops::unregister_session(&state.network_client, logical_session_id);
            }
            return Err(error);
        }

        let local_disk_id = runtime_store.allocate_local_disk_id();
        runtime_store.insert_runtime(build_confirmed_preview_runtime(
            &local_disk_id,
            selection,
            metadata,
        ));
        if let Err(error) = persistence_service::save_client_state(&state.backend, runtime_store) {
            let _ = runtime_store.remove_runtime(&local_disk_id);
            if rebuilt_session {
                session_ops::unregister_session(&state.network_client, logical_session_id);
            }
            return Err(error);
        }
        let mut network_client = lock_network_client(&state.network_client);
        network_client.insert_opened_session(OpenedNetworkDiskSession {
            logical_session_id,
            key,
            session,
            metadata,
        });
    }

    Ok(())
}

pub(super) fn build_confirmed_preview_runtime(
    local_disk_id: &str,
    selection: &BrowserImportPreviewPreparedSelection,
    metadata: SessionMetadata,
) -> DiskRuntime {
    let mut runtime = DiskRuntime::new_network(
        local_disk_id.to_string(),
        selection.display_name.clone(),
        false,
        selection.server_url.clone(),
        selection.remote_disk_id.clone(),
        selection.claim_code.clone(),
        metadata.disk_size_bytes,
        false,
        false,
        false,
        0,
        metadata.read_only,
    );
    runtime.set_network_unmounted(metadata.disk_size_bytes, metadata.read_only);
    runtime
}
