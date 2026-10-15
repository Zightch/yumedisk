//! Entry preview fetch and the confirm-time session preparation pipeline.

use super::dismiss::cleanup_prepared_preview_session;
use super::dto::EntryPreviewResponse;
use super::dto::ProtocolError;
use super::presentation::publish_preview_update;
use super::protocol::parse_protocol_uri;
use super::support::current_time_millis;
#[cfg(test)]
use crate::api_error::ApiError;
use crate::network::lock_network_client;
use crate::network::session_ops;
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
use crate::workflow::network_runtime;
use network_core::client::DiskSession;
use network_core::client::SessionMetadata;
use network_core::config::NetworkRuntimeConfig;
use network_core::config::ServerUrl;
use reqwest::StatusCode;
use std::thread;
use tauri::AppHandle;
use tauri::Manager;
pub fn resolve_entry_preview(
    protocol_uri: &str,
) -> Result<BrowserImportPreviewResolvedItemData, ProtocolError> {
    let route = parse_protocol_uri(protocol_uri)?;
    let entry_preview = fetch_entry_preview(&route.entry_url)?;
    let server_url = ServerUrl::parse(&entry_preview.server_url).map_err(|_| {
        ProtocolError::new(
            "entry_server_url_invalid",
            None,
            Some(route.entry_url.clone()),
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
        Ok((remote_disk_id, logical_session_id, session, metadata)) => {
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
        network_core::client::LogicalSessionId,
        DiskSession,
        SessionMetadata,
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
        network_runtime::sync_runtime_state(
            &state.backend,
            disk_catalog.runtime_store_mut(),
            &state.network_client,
        );
    }

    let server_url =
        ServerUrl::parse(&task.server_url).map_err(|_| "服务器 URL 无效".to_string())?;
    let credentials = network_core::client::AuthCredentials::from_claim_code(&task.claim_code)
        .map_err(|_| "认证或会话打开失败".to_string())?;
    let key = NetworkDiskKey::new(server_url.to_string(), credentials.disk_id().to_string());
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

    let opened = match session_ops::open_session(
        &state.network_client,
        server_url.clone(),
        &task.claim_code,
        NetworkRuntimeConfig {
            compression_enabled: false,
        },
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
        session_ops::unregister_session(&state.network_client, opened.logical_session_id);
        return Err(error.message);
    }

    Ok((
        opened.disk_id,
        opened.logical_session_id,
        opened.session,
        opened.metadata,
    ))
}

#[cfg(test)]
pub(super) fn ensure_preview_network_disk_is_unique(
    runtime_store: &DiskRuntimeStore,
    network_client: &NetworkClientState,
    key: &NetworkDiskKey,
    metadata: &SessionMetadata,
) -> Result<(), ApiError> {
    uniqueness::ensure_unique_network_key(runtime_store, network_client, key, None).and_then(|()| {
        uniqueness::ensure_unique_network_backend(
            network_client,
            key.server_url.as_str(),
            &metadata.backend_id,
            None,
        )
    })
}

pub(super) fn fetch_entry_preview(entry_url: &str) -> Result<EntryPreviewResponse, ProtocolError> {
    let client = reqwest::blocking::Client::builder().build().map_err(|_| {
        ProtocolError::new("entry_request_failed", None, Some(entry_url.to_string()))
    })?;
    let response = client.get(entry_url).send().map_err(|error| {
        ProtocolError::new(
            "entry_request_failed",
            error.status().map(|status| StatusCode::as_u16(&status)),
            Some(entry_url.to_string()),
        )
    })?;
    let status = response.status();
    if !status.is_success() {
        return Err(ProtocolError::new(
            "entry_http_status",
            Some(status.as_u16()),
            Some(entry_url.to_string()),
        ));
    }

    response.json::<EntryPreviewResponse>().map_err(|_| {
        ProtocolError::new(
            "entry_json_invalid",
            Some(status.as_u16()),
            Some(entry_url.to_string()),
        )
    })
}
