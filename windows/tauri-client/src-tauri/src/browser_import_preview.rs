use std::thread;
use std::time::{SystemTime, UNIX_EPOCH};

use network_core::client::DiskSession;
use network_core::client::SessionMetadata;
use network_core::config::NetworkRuntimeConfig;
use network_core::config::ServerUrl;
use reqwest::StatusCode;
use serde::Deserialize;
use tauri::{AppHandle, Emitter, Manager};
use url::Url;

use crate::api_error::ApiError;
use crate::backend::persistence_service;
use crate::commands::window;
use crate::network::lock_network_client;
use crate::network::session_ops;
use crate::network::uniqueness;
use crate::state::browser_import_preview::{
    BrowserImportPreviewCleanupPlan, BrowserImportPreviewDismissOutcome,
    BrowserImportPreviewPrepareStoreResult, BrowserImportPreviewPrepareTask,
    BrowserImportPreviewPreparedSelection, BrowserImportPreviewPresentationUpdate,
    BrowserImportPreviewResolvedItemData, BrowserImportPreviewStackSnapshot,
    ConfirmBrowserImportPreviewError, DismissBrowserImportPreviewError,
};
use crate::state::client_state::ClientState;
use crate::state::disk_runtime::DiskRuntime;
#[cfg(test)]
use crate::state::disk_runtime::DiskRuntimeStore;
#[cfg(test)]
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::{NetworkDiskKey, OpenedNetworkDiskSession};
use crate::workflow::network_recovery;
use crate::workflow::network_runtime;

pub const BROWSER_IMPORT_PREVIEW_STACK_CHANGED_EVENT: &str = "browser-import-preview-stack-changed";

const PROTOCOL_SCHEME: &str = "yumedisk";
const IMPORT_NETWORK_DISK_ACTION: &str = "import-network-disk";
const DIAGNOSTICS_ACTION: &str = "diagnostics";
const NETWORK_ACTION: &str = "network";
const RETRY_INVALID_NETWORK_DISKS_ACTION: &str = "retry-invalid-network-disks";

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ProtocolAction {
    ImportNetworkDisk,
    StartDiagnostics,
    StopDiagnostics,
    RetryInvalidNetworkDisks,
}

#[derive(Debug, Clone, PartialEq, Eq)]
struct ProtocolRoute {
    entry_url: String,
}

#[derive(Debug, Clone, PartialEq, Eq, Deserialize)]
struct EntryPreviewResponse {
    display_name: String,
    server_url: String,
    claim_code: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProtocolError {
    reason: &'static str,
    status_code: Option<u16>,
    entry_url: Option<String>,
}

impl ProtocolError {
    fn new(reason: &'static str, status_code: Option<u16>, entry_url: Option<String>) -> Self {
        Self {
            reason,
            status_code,
            entry_url,
        }
    }

    pub fn reason(&self) -> &'static str {
        self.reason
    }

    pub fn status_code(&self) -> Option<u16> {
        self.status_code
    }

    pub fn entry_url(&self) -> Option<&str> {
        self.entry_url.as_deref()
    }
}

pub fn handle_protocol_activation(app: AppHandle, protocol_uri: String) {
    match parse_protocol_action(&protocol_uri) {
        Ok(ProtocolAction::RetryInvalidNetworkDisks) => {
            let Some(state) = app.try_state::<ClientState>() else {
                return;
            };
            let _ = network_recovery::request_retry_invalid_network_disks(&app, &state);
            return;
        }
        Ok(ProtocolAction::StartDiagnostics) => {
            #[cfg(target_os = "windows")]
            {
                match crate::diagnostics::start() {
                    Ok(_) => {
                        let _ = app.emit(crate::diagnostics::STATUS_CHANGED_EVENT, ());
                    }
                    Err(error) => {
                        eprintln!("diagnostics_start_from_protocol_failed: {error}");
                        let _ = app.emit(crate::diagnostics::STATUS_CHANGED_EVENT, ());
                    }
                }
            }
            return;
        }
        Ok(ProtocolAction::StopDiagnostics) => {
            #[cfg(target_os = "windows")]
            {
                match crate::diagnostics::stop() {
                    Ok(_) => {
                        let _ = app.emit(crate::diagnostics::STATUS_CHANGED_EVENT, ());
                    }
                    Err(error) => {
                        eprintln!("diagnostics_stop_from_protocol_failed: {error}");
                        let _ = app.emit(crate::diagnostics::STATUS_CHANGED_EVENT, ());
                    }
                }
            }
            return;
        }
        Ok(ProtocolAction::ImportNetworkDisk) => {}
        Err(error) => {
            log_protocol_error(&error);
            return;
        }
    }
    let Some(state) = app.try_state::<ClientState>() else {
        return;
    };
    let activation_sequence = state.reserve_browser_import_activation_sequence();
    let app_for_worker = app.clone();

    thread::spawn(move || match resolve_entry_preview(&protocol_uri) {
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
        Err(error) => log_protocol_error(&error),
    });
}

pub fn handle_startup_action(app: &AppHandle, protocol_uri: &str) {
    handle_protocol_activation(app.clone(), protocol_uri.to_string());
}

pub fn emit_visible_preview_stack_if_needed(app: &AppHandle, state: &ClientState) {
    if !state.is_main_window_ready() || !state.is_app_session_ready() {
        return;
    }

    let update = {
        let mut preview_state = state
            .browser_import_preview
            .lock()
            .expect("browser import preview mutex should not be poisoned");
        preview_state.sync_presentation()
    };
    if update.snapshot.entries.is_empty() {
        return;
    }
    publish_preview_update(app, update);
}

pub fn emit_browser_import_preview_stack_changed(
    app: &AppHandle,
    snapshot: &BrowserImportPreviewStackSnapshot,
) {
    let _ = app.emit(BROWSER_IMPORT_PREVIEW_STACK_CHANGED_EVENT, snapshot.clone());
}

pub fn dismiss_preview(
    app: &AppHandle,
    preview_id: u64,
) -> Result<BrowserImportPreviewStackSnapshot, ApiError> {
    let state = app
        .try_state::<ClientState>()
        .ok_or_else(client_state_missing_error)?;
    let BrowserImportPreviewDismissOutcome { update, cleanup } = {
        let mut preview_state = state
            .browser_import_preview
            .lock()
            .expect("browser import preview mutex should not be poisoned");
        preview_state
            .dismiss_top(preview_id)
            .map_err(map_dismiss_error)?
    };

    cleanup_dismissed_preview(&state, cleanup);
    let snapshot = update.snapshot.clone();
    publish_preview_update(app, update);

    Ok(snapshot)
}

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

fn sync_preview_presentation_if_ready(
    app: &AppHandle,
) -> Option<BrowserImportPreviewPresentationUpdate> {
    let state = app.try_state::<ClientState>()?;
    if !state.is_main_window_ready() || !state.is_app_session_ready() {
        return None;
    }

    let mut preview_state = state
        .browser_import_preview
        .lock()
        .expect("browser import preview mutex should not be poisoned");
    Some(preview_state.sync_presentation())
}

fn publish_preview_update(app: &AppHandle, update: BrowserImportPreviewPresentationUpdate) {
    emit_browser_import_preview_stack_changed(app, &update.snapshot);
    if let Some(task) = update.next_prepare_task {
        spawn_prepare_task(app.clone(), task);
    }
}

fn spawn_prepare_task(app: AppHandle, task: BrowserImportPreviewPrepareTask) {
    thread::spawn(move || run_prepare_task(app, task));
}

fn run_prepare_task(app: AppHandle, task: BrowserImportPreviewPrepareTask) {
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

fn prepare_preview_session(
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
        if let Err(error) =
            uniqueness::ensure_unique_network_key(disk_catalog.runtime_store(), &network_client, &key, None)
        {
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
fn ensure_preview_network_disk_is_unique(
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

fn cleanup_dismissed_preview(state: &ClientState, cleanup: BrowserImportPreviewCleanupPlan) {
    match cleanup {
        BrowserImportPreviewCleanupPlan::None => {}
        BrowserImportPreviewCleanupPlan::Session {
            logical_session_id,
            session,
        } => {
            cleanup_prepared_preview_session(state, logical_session_id, &session);
        }
    }
}

fn cleanup_prepared_preview_session(
    state: &ClientState,
    logical_session_id: network_core::client::LogicalSessionId,
    _session: &DiskSession,
) {
    session_ops::unregister_session(&state.network_client, logical_session_id);
}

fn submit_confirmed_preview(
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

fn build_confirmed_preview_runtime(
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

fn parse_protocol_uri(protocol_uri: &str) -> Result<ProtocolRoute, ProtocolError> {
    let parsed = Url::parse(protocol_uri)
        .map_err(|_| ProtocolError::new("invalid_protocol_uri", None, None))?;
    if parsed.scheme() != PROTOCOL_SCHEME {
        return Err(ProtocolError::new("invalid_protocol_uri", None, None));
    }

    let action = parsed
        .host_str()
        .filter(|value| !value.is_empty())
        .map(ToOwned::to_owned)
        .unwrap_or_else(|| parsed.path().trim_matches('/').to_string());
    if action != IMPORT_NETWORK_DISK_ACTION {
        return Err(ProtocolError::new(
            "unsupported_protocol_action",
            None,
            None,
        ));
    }

    let entry_url = parsed
        .query_pairs()
        .find_map(|(key, value)| (key == "entry").then(|| value.into_owned()))
        .ok_or_else(|| ProtocolError::new("missing_entry", None, None))?;
    let entry_parsed = Url::parse(&entry_url)
        .map_err(|_| ProtocolError::new("invalid_entry_url", None, Some(entry_url.clone())))?;
    match entry_parsed.scheme() {
        "http" | "https" => Ok(ProtocolRoute { entry_url }),
        _ => Err(ProtocolError::new(
            "invalid_entry_url",
            None,
            Some(entry_url),
        )),
    }
}

pub fn parse_protocol_action(protocol_uri: &str) -> Result<ProtocolAction, ProtocolError> {
    let parsed = Url::parse(protocol_uri)
        .map_err(|_| ProtocolError::new("invalid_protocol_uri", None, None))?;
    if parsed.scheme() != PROTOCOL_SCHEME {
        return Err(ProtocolError::new("invalid_protocol_uri", None, None));
    }
    let action = parsed
        .host_str()
        .filter(|value| !value.is_empty())
        .map(ToOwned::to_owned)
        .unwrap_or_else(|| parsed.path().trim_matches('/').to_string());
    match action.as_str() {
        IMPORT_NETWORK_DISK_ACTION => Ok(ProtocolAction::ImportNetworkDisk),
        NETWORK_ACTION => {
            if parsed.host_str() != Some(NETWORK_ACTION) || !parsed.path().is_empty() {
                return Err(ProtocolError::new("invalid_network_action", None, None));
            }
            let mut pairs = parsed.query_pairs();
            let is_exact = pairs.next().is_some_and(|(key, value)| {
                key == "action" && value == RETRY_INVALID_NETWORK_DISKS_ACTION
            }) && pairs.next().is_none();
            if is_exact {
                Ok(ProtocolAction::RetryInvalidNetworkDisks)
            } else {
                Err(ProtocolError::new("invalid_network_action", None, None))
            }
        }
        DIAGNOSTICS_ACTION => match parsed
            .query_pairs()
            .find_map(|(key, value)| (key == "action").then(|| value.into_owned()))
            .as_deref()
        {
            Some("start") => Ok(ProtocolAction::StartDiagnostics),
            Some("stop") => Ok(ProtocolAction::StopDiagnostics),
            _ => Err(ProtocolError::new("invalid_diagnostics_action", None, None)),
        },
        _ => Err(ProtocolError::new(
            "unsupported_protocol_action",
            None,
            None,
        )),
    }
}

fn fetch_entry_preview(entry_url: &str) -> Result<EntryPreviewResponse, ProtocolError> {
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

fn current_time_millis() -> u64 {
    let Ok(duration) = SystemTime::now().duration_since(UNIX_EPOCH) else {
        return 0;
    };
    duration.as_millis().min(u64::MAX as u128) as u64
}

fn client_state_missing_error() -> ApiError {
    ApiError::new("client-state-missing", "客户端状态不可用", None)
}

fn map_dismiss_error(error: DismissBrowserImportPreviewError) -> ApiError {
    match error {
        DismissBrowserImportPreviewError::EmptyStack => ApiError::new(
            "browser-import-preview-empty",
            "预览栈为空",
            Some("当前没有可关闭的浏览器导入预览".to_string()),
        ),
        DismissBrowserImportPreviewError::PreviewNotFound { preview_id } => ApiError::new(
            "browser-import-preview-not-found",
            "预览不存在",
            Some(format!("preview_id={}", preview_id)),
        ),
        DismissBrowserImportPreviewError::PreviewNotTop {
            preview_id,
            top_preview_id,
        } => ApiError::new(
            "browser-import-preview-not-top",
            "只能关闭当前栈顶预览",
            Some(format!(
                "preview_id={} top_preview_id={}",
                preview_id, top_preview_id
            )),
        ),
    }
}

fn map_confirm_selection_error(error: ConfirmBrowserImportPreviewError) -> ApiError {
    match error {
        ConfirmBrowserImportPreviewError::EmptyStack => ApiError::new(
            "browser-import-preview-empty",
            "预览栈为空",
            Some("当前没有可确认的浏览器导入预览".to_string()),
        ),
        ConfirmBrowserImportPreviewError::PreviewNotFound { preview_id } => ApiError::new(
            "browser-import-preview-not-found",
            "预览不存在",
            Some(format!("preview_id={}", preview_id)),
        ),
        ConfirmBrowserImportPreviewError::PreviewNotTop {
            preview_id,
            top_preview_id,
        } => ApiError::new(
            "browser-import-preview-not-top",
            "只能确认当前栈顶预览",
            Some(format!(
                "preview_id={} top_preview_id={}",
                preview_id, top_preview_id
            )),
        ),
        ConfirmBrowserImportPreviewError::PreviewPreparing { preview_id } => ApiError::new(
            "browser-import-preview-preparing",
            "当前预览仍在加载",
            Some(format!("preview_id={}", preview_id)),
        ),
        ConfirmBrowserImportPreviewError::PreviewFailed { preview_id } => ApiError::new(
            "browser-import-preview-failed",
            "当前预览加载失败",
            Some(format!("preview_id={}", preview_id)),
        ),
    }
}

fn log_protocol_error(error: &ProtocolError) {
    eprintln!(
        "browser_import_preview_error reason=\"{}\" status={} entry=\"{}\"",
        error.reason(),
        error.status_code().unwrap_or_default(),
        error.entry_url().unwrap_or("-"),
    );
}

#[cfg(test)]
mod tests {
    use super::BrowserImportPreviewPreparedSelection;
    use super::ProtocolAction;
    use super::ensure_preview_network_disk_is_unique;
    use super::parse_protocol_action;
    use super::parse_protocol_uri;
    use super::resolve_entry_preview;
    use std::io::{Read, Write};
    use std::net::TcpListener;
    use std::thread;

    use network_core::client::DiskSession;
    use network_core::client::LogicalSessionId;
    use network_core::client::SessionMetadata;
    use network_core::test_support::stage_connection;

    use crate::state::disk_runtime::DiskRuntime;
    use crate::state::disk_runtime::DiskRuntimeStore;
    use crate::state::network_client::NetworkClientState;
    use crate::state::network_client::NetworkDiskKey;
    use crate::state::network_client::OpenedNetworkDiskSession;

    #[test]
    fn parses_diagnostics_protocol_actions() {
        assert_eq!(
            parse_protocol_action("yumedisk://diagnostics?action=start").expect("start"),
            ProtocolAction::StartDiagnostics
        );
        assert_eq!(
            parse_protocol_action("yumedisk://diagnostics?action=stop").expect("stop"),
            ProtocolAction::StopDiagnostics
        );
    }

    #[test]
    fn rejects_unknown_diagnostics_action() {
        let error = parse_protocol_action("yumedisk://diagnostics?action=restart")
            .expect_err("unknown action should fail");
        assert_eq!(error.reason(), "invalid_diagnostics_action");
    }

    #[test]
    fn parses_retry_invalid_network_disks_protocol_action() {
        assert_eq!(
            parse_protocol_action("yumedisk://network?action=retry-invalid-network-disks")
                .expect("retry action should parse"),
            ProtocolAction::RetryInvalidNetworkDisks
        );
    }

    #[test]
    fn rejects_invalid_network_protocol_action_shapes() {
        for uri in [
            "yumedisk://network",
            "yumedisk://network?action=retry-invalid-network-disks&extra=1",
            "yumedisk://network?action=retry-other",
            "yumedisk://network/extra?action=retry-invalid-network-disks",
            "yumedisk:///network?action=retry-invalid-network-disks",
        ] {
            let error = parse_protocol_action(uri).expect_err("invalid action should reject");
            assert_eq!(error.reason(), "invalid_network_action", "uri={uri}");
        }
        assert_eq!(
            parse_protocol_action("yumedisk://other?action=retry-invalid-network-disks")
                .expect_err("wrong host should reject")
                .reason(),
            "unsupported_protocol_action"
        );
    }

    #[test]
    fn prepared_selection_retains_terminal_session_and_metadata() {
        let session = DiskSession::new(
            stage_connection("zydn://127.0.0.1:9736", 41),
            41,
            network_core::config::NetworkRuntimeConfigHandle::default(),
        )
        .expect("session should build");
        session.close().expect("session should close");
        let selection = BrowserImportPreviewPreparedSelection {
            display_name: "disk-a".to_string(),
            server_url: "zydn://127.0.0.1:9736".to_string(),
            claim_code: "claim".to_string(),
            remote_disk_id: "A1b2C3d4E5f6G7h8".to_string(),
            logical_session_id: LogicalSessionId::new(41),
            session,
            metadata: SessionMetadata {
                disk_size_bytes: 4096,
                read_only: false,
                backend_id: [0; 16],
            },
        };

        assert!(selection.session.is_closed());
        assert_eq!(selection.metadata.disk_size_bytes, 4096);
    }

    #[test]
    fn preview_uniqueness_rejects_an_existing_network_disk_key() {
        let server_url = "zydn://127.0.0.1:9741";
        let remote_disk_id = "A1b2C3d4E5f6G7h8";
        let key = NetworkDiskKey::new(server_url, remote_disk_id);
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(DiskRuntime::new_network(
            "disk-1".to_string(),
            "existing-disk".to_string(),
            false,
            server_url.to_string(),
            remote_disk_id.to_string(),
            "claim".to_string(),
            4096,
            false,
            false,
            false,
            0,
            false,
        ));

        let error = ensure_preview_network_disk_is_unique(
            &runtime_store,
            &NetworkClientState::default(),
            &key,
            &SessionMetadata {
                disk_size_bytes: 4096,
                read_only: false,
                backend_id: [1; 16],
            },
        )
        .expect_err("an existing network disk key should be rejected");

        assert_eq!(error.code, "network-disk-duplicate");
    }

    #[test]
    fn preview_uniqueness_rejects_an_existing_backend() {
        let server_url = "zydn://127.0.0.1:9742";
        let connection = stage_connection(server_url, 42);
        let session = DiskSession::new(
            connection,
            42,
            network_core::config::NetworkRuntimeConfigHandle::default(),
        )
        .expect("existing session should build");
        let mut network_client = NetworkClientState::default();
        network_client.insert_opened_session(OpenedNetworkDiskSession {
            logical_session_id: LogicalSessionId::new(42),
            key: NetworkDiskKey::new(server_url, "existing-disk"),
            session,
            metadata: SessionMetadata {
                disk_size_bytes: 4096,
                read_only: false,
                backend_id: [2; 16],
            },
        });

        let error = ensure_preview_network_disk_is_unique(
            &DiskRuntimeStore::default(),
            &network_client,
            &NetworkDiskKey::new(server_url, "new-disk"),
            &SessionMetadata {
                disk_size_bytes: 4096,
                read_only: true,
                backend_id: [2; 16],
            },
        )
        .expect_err("an existing backend should be rejected");

        assert_eq!(error.code, "network-backend-conflict");
    }

    #[test]
    fn preview_uniqueness_accepts_a_new_key_and_backend() {
        let error = ensure_preview_network_disk_is_unique(
            &DiskRuntimeStore::default(),
            &NetworkClientState::default(),
            &NetworkDiskKey::new("zydn://127.0.0.1:9743", "new-disk"),
            &SessionMetadata {
                disk_size_bytes: 4096,
                read_only: false,
                backend_id: [3; 16],
            },
        );

        assert!(error.is_ok());
    }

    #[test]
    fn parses_import_network_disk_protocol_uri() {
        let route = parse_protocol_uri(
            "yumedisk://import-network-disk?entry=http%3A%2F%2F127.0.0.1%3A39081%2Fapi%2Fbrowser-import%2Fentry%3Ftoken%3Dabc",
        )
        .expect("route should parse");
        assert_eq!(
            route.entry_url,
            "http://127.0.0.1:39081/api/browser-import/entry?token=abc"
        );
    }

    #[test]
    fn rejects_protocol_uri_without_entry() {
        let error = parse_protocol_uri("yumedisk://import-network-disk")
            .expect_err("route should reject missing entry");
        assert_eq!(error.reason(), "missing_entry");
    }

    #[test]
    fn resolves_entry_preview_from_http_endpoint() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            let mut request = [0_u8; 2048];
            let _ = stream.read(&mut request);
            let body = r#"{"display_name":"disk-a","server_url":"zydn://127.0.0.1:9736","claim_code":"claim-1"}"#;
            let response = format!(
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                body.len(),
                body
            );
            stream
                .write_all(response.as_bytes())
                .expect("response should write");
        });
        let protocol_uri = format!(
            "yumedisk://import-network-disk?entry={}",
            url::form_urlencoded::byte_serialize(
                format!("http://{}/api/browser-import/entry?token=abc", address).as_bytes()
            )
            .collect::<String>()
        );

        let preview = resolve_entry_preview(&protocol_uri).expect("preview should resolve");
        assert_eq!(preview.display_name, "disk-a");
        assert_eq!(preview.server_url, "zydn://127.0.0.1:9736");
        assert_eq!(preview.claim_code, "claim-1");
        assert!(preview.received_at_ms > 0);
    }

    #[test]
    fn rejects_entry_preview_with_invalid_server_url() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            let mut request = [0_u8; 2048];
            let _ = stream.read(&mut request);
            let body =
                r#"{"display_name":"disk-b","server_url":"127.0.0.1:9737","claim_code":"claim-2"}"#;
            let response = format!(
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                body.len(),
                body
            );
            stream
                .write_all(response.as_bytes())
                .expect("response should write");
        });
        let protocol_uri = format!(
            "yumedisk://import-network-disk?entry={}",
            url::form_urlencoded::byte_serialize(
                format!("http://{}/api/browser-import/entry?token=def", address).as_bytes()
            )
            .collect::<String>()
        );

        let error = resolve_entry_preview(&protocol_uri).expect_err("server URL should fail");
        assert_eq!(error.reason(), "entry_server_url_invalid");
    }
}
