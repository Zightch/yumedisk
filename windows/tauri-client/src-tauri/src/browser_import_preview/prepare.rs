//! Entry preview fetch, activation intake and the confirm-time session preparation pipeline.

use super::dismiss::cleanup_prepared_preview_session;
use super::dto::EntryPreviewError;
use super::dto::EntryPreviewResponse;
use super::presentation::publish_preview_update;
use super::presentation::sync_preview_presentation_if_ready;
use super::support::current_time_millis;
#[cfg(test)]
use crate::api_error::ApiError;
use crate::commands::window;
use crate::disk;
use crate::network::handover;
use crate::network::lock_network_client;
use crate::network::uniqueness;
use crate::state::browser_import_preview::BrowserImportPreviewPrepareStoreResult;
use crate::state::browser_import_preview::BrowserImportPreviewPrepareTask;
use crate::state::browser_import_preview::BrowserImportPreviewResolvedItemData;
use crate::state::client_state::ClientState;
#[cfg(test)]
use crate::state::disk_runtime::DiskRuntimeStore;
#[cfg(test)]
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkDiskKey;
use compact::CompactSession;
use network_core::AuthCredentials;
use network_core::DiskSession;
use network_core::LogicalSessionId;
use network_core::ServerUrl;
use network_core::SessionMetadata;
use reqwest::StatusCode;
use std::sync::Arc;
use std::thread;
use tauri::AppHandle;
use tauri::Manager;

pub fn accept_import_activation(app: AppHandle, entry_url: String) {
    let Some(state) = app.try_state::<ClientState>() else {
        return;
    };
    let activation_sequence = state.reserve_browser_import_activation_sequence();
    let app_for_worker = app.clone();

    thread::spawn(move || match resolve_entry_preview(&entry_url) {
        Ok(preview) => {
            let Some(state) = app_for_worker.try_state::<ClientState>() else {
                return;
            };
            {
                let mut preview_state = state
                    .browser_import_preview
                    .lock()
                    .expect("browser import preview mutex should not be poisoned");
                preview_state.insert_resolved(activation_sequence, preview);
            }

            let app_for_main = app_for_worker.clone();
            let app_for_main_closure = app_for_main.clone();
            let _ = app_for_main.run_on_main_thread(move || {
                let _ = window::request_or_show_main_window(&app_for_main_closure);
                if let Some(update) = sync_preview_presentation_if_ready(&app_for_main_closure) {
                    publish_preview_update(&app_for_main_closure, update);
                }
            });
        }
        Err(error) => super::support::log_protocol_error(&error),
    });
}

pub fn resolve_entry_preview(
    entry_url: &str,
) -> Result<BrowserImportPreviewResolvedItemData, EntryPreviewError> {
    let entry_preview = fetch_entry_preview(entry_url)?;
    let server_url = ServerUrl::parse(&entry_preview.server_url).map_err(|_| {
        EntryPreviewError::new(
            "entry_server_url_invalid",
            None,
            Some(entry_url.to_string()),
        )
    })?;
    Ok(BrowserImportPreviewResolvedItemData {
        display_name: entry_preview.display_name,
        server_url: server_url.to_string(),
        claim_code: entry_preview.claim_code,
        received_at_ms: current_time_millis(),
    })
}

pub(super) fn spawn_prepare_task(app: AppHandle, task: BrowserImportPreviewPrepareTask) {
    thread::spawn(move || run_prepare_task(app, task));
}

pub(super) fn run_prepare_task(app: AppHandle, task: BrowserImportPreviewPrepareTask) {
    match prepare_preview_session(&app, &task) {
        Ok((remote_disk_id, logical_session_id, session, metadata, compact)) => {
            let Some(state) = app.try_state::<ClientState>() else {
                return;
            };
            let outcome = {
                let mut preview_state = state
                    .browser_import_preview
                    .lock()
                    .expect("browser import preview mutex should not be poisoned");
                preview_state.complete_prepare_success(
                    task.preview_id,
                    remote_disk_id,
                    logical_session_id,
                    session,
                    metadata,
                    compact,
                )
            };

            if outcome.store_result == BrowserImportPreviewPrepareStoreResult::Discarded
                && let Some(discarded_session) = outcome.discarded_session
            {
                cleanup_prepared_preview_session(
                    &state,
                    outcome
                        .discarded_logical_session_id
                        .expect("discarded session should retain its logical id"),
                    &discarded_session,
                );
            }

            if !outcome.update.snapshot.entries.is_empty()
                || outcome.update.next_prepare_task.is_some()
            {
                publish_preview_update(&app, outcome.update);
            }
        }
        Err(error_text) => {
            let Some(state) = app.try_state::<ClientState>() else {
                return;
            };
            let update = {
                let mut preview_state = state
                    .browser_import_preview
                    .lock()
                    .expect("browser import preview mutex should not be poisoned");
                preview_state.complete_prepare_failure(task.preview_id, error_text)
            };
            if !update.snapshot.entries.is_empty() || update.next_prepare_task.is_some() {
                publish_preview_update(&app, update);
            }
        }
    }
}

pub(super) fn prepare_preview_session(
    app: &AppHandle,
    task: &BrowserImportPreviewPrepareTask,
) -> Result<
    (
        String,
        LogicalSessionId,
        DiskSession,
        SessionMetadata,
        Arc<CompactSession>,
    ),
    String,
> {
    let Some(state) = app.try_state::<ClientState>() else {
        return Err("客户端状态不可用".to_string());
    };

    {
        let mut disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        disk::reconcile_locked(&state, &mut disk_catalog);
    }

    let server_url =
        ServerUrl::parse(&task.server_url).map_err(|_| "服务器 URL 无效".to_string())?;
    let credentials = AuthCredentials::from_claim_code(&task.claim_code)
        .map_err(|_| "认证或会话打开失败".to_string())?;
    let expected_remote_disk_id = credentials.disk_id().to_string();
    let key = NetworkDiskKey::new(server_url.to_string(), expected_remote_disk_id.clone());
    {
        let disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        let network_client = lock_network_client(&state.network_client);
        if let Err(error) = uniqueness::ensure_unique_network_key(
            disk_catalog.runtime_store(),
            &network_client,
            &key,
            None,
        ) {
            return Err(error.message);
        }
    }

    let opened = match handover::open_new_handover_session(
        &state.network_client,
        server_url,
        &expected_remote_disk_id,
        &task.claim_code,
        false,
    ) {
        Ok(opened) => opened,
        Err(_) => return Err("认证或会话打开失败".to_string()),
    };

    let uniqueness_result = {
        let network_client = lock_network_client(&state.network_client);
        uniqueness::ensure_unique_network_backend(
            &network_client,
            key.server_url.as_str(),
            &opened.metadata.backend_id,
            None,
        )
    };
    if let Err(error) = uniqueness_result {
        opened.close_if_created();
        return Err(error.message);
    }

    Ok((
        opened.key.remote_disk_id,
        opened.logical_session_id,
        opened.session,
        opened.metadata,
        opened.compact,
    ))
}

#[cfg(test)]
pub(super) fn ensure_preview_network_disk_is_unique(
    runtime_store: &DiskRuntimeStore,
    network_client: &NetworkClientState,
    key: &NetworkDiskKey,
    metadata: &SessionMetadata,
) -> Result<(), ApiError> {
    uniqueness::ensure_unique_network_disk(
        runtime_store,
        network_client,
        key,
        &metadata.backend_id,
        None,
    )
}

pub(super) fn fetch_entry_preview(
    entry_url: &str,
) -> Result<EntryPreviewResponse, EntryPreviewError> {
    let client = reqwest::blocking::Client::builder().build().map_err(|_| {
        EntryPreviewError::new("entry_request_failed", None, Some(entry_url.to_string()))
    })?;
    let response = client.get(entry_url).send().map_err(|error| {
        EntryPreviewError::new(
            "entry_request_failed",
            error.status().map(|status| StatusCode::as_u16(&status)),
            Some(entry_url.to_string()),
        )
    })?;
    let status = response.status();
    if !status.is_success() {
        return Err(EntryPreviewError::new(
            "entry_http_status",
            Some(status.as_u16()),
            Some(entry_url.to_string()),
        ));
    }

    response.json::<EntryPreviewResponse>().map_err(|_| {
        EntryPreviewError::new(
            "entry_json_invalid",
            Some(status.as_u16()),
            Some(entry_url.to_string()),
        )
    })
}
