use std::sync::Mutex;

use serde::Deserialize;
use serde::Serialize;

use backend_rust::BackendContext;
use network_core::client::AuthCredentials;
use network_core::client::LogicalSessionId;
use network_core::client::NetworkClientError;
use network_core::config::NetworkRuntimeConfig;

use crate::api_error::ApiError;
use crate::backend::persistence_service;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkCreateDraft;
use crate::state::network_client::NetworkDiskKey;
use crate::state::network_client::NetworkDraftItem;
use crate::state::network_client::OpenedNetworkDiskSession;

use super::lock_network_client;
use super::session_ops;
use super::uniqueness;
use super::validation;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct NetworkDraftItemSnapshot {
    pub disk_name: String,
    pub server_url: String,
    pub remote_disk_id: String,
    pub capacity_bytes: u64,
    pub read_only: bool,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct NetworkCreateDraftSnapshot {
    pub draft_id: String,
    pub server_url: String,
    pub items: Vec<NetworkDraftItemSnapshot>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct NetworkDraftErrorSnapshot {
    pub code: String,
    pub message: String,
    pub detail: Option<String>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct NetworkDraftItemErrorSnapshot {
    pub remote_disk_id: String,
    pub error: NetworkDraftErrorSnapshot,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct NetworkDraftSubmissionSnapshot {
    pub committed: bool,
    pub connection_error: Option<NetworkDraftErrorSnapshot>,
    pub item_errors: Vec<NetworkDraftItemErrorSnapshot>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CreateNetworkDraftRequest {
    pub server_url: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AddNetworkDraftItemRequest {
    pub draft_id: String,
    pub disk_name: String,
    pub claim_code: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct RemoveNetworkDraftItemRequest {
    pub draft_id: String,
    pub remote_disk_id: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SubmitNetworkDraftRequest {
    pub draft_id: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DisposeNetworkDraftRequest {
    pub draft_id: String,
}

#[derive(Debug)]
pub struct PreparedNetworkDraftItem {
    draft_id: String,
    server_url: String,
    item: NetworkDraftItem,
}

#[derive(Debug)]
pub struct PreparedNetworkDraftSubmission {
    draft: NetworkCreateDraft,
    draft_revision: u64,
}

enum NetworkDraftSubmissionValidationError {
    Draft(ApiError),
    ItemErrors(Vec<NetworkDraftItemErrorSnapshot>),
}

pub fn test_connection(
    network_client_mutex: &Mutex<NetworkClientState>,
    server_url: &str,
) -> Result<(), ApiError> {
    let server_url = validation::validate_server_url(server_url)?;
    session_ops::test_connection(network_client_mutex, &server_url).map_err(map_connect_error)
}

pub fn create_network_draft(
    network_client_mutex: &Mutex<NetworkClientState>,
    request: CreateNetworkDraftRequest,
) -> Result<NetworkCreateDraftSnapshot, ApiError> {
    let server_url = validation::validate_server_url(&request.server_url)?;
    session_ops::acquire_endpoint(network_client_mutex, &server_url).map_err(map_connect_error)?;
    let mut network_client = lock_network_client(network_client_mutex);
    let draft_id = network_client.allocate_draft_id();
    let draft = NetworkCreateDraft::new(draft_id.clone(), server_url.to_string());
    let snapshot = map_draft_snapshot(&draft);
    network_client.insert_draft(draft);
    Ok(snapshot)
}

#[cfg(test)]
pub fn add_network_draft_item(
    runtime_store: &DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    request: AddNetworkDraftItemRequest,
) -> Result<NetworkCreateDraftSnapshot, ApiError> {
    validate_network_draft_item(runtime_store, network_client_mutex, &request)?;
    let prepared = prepare_network_draft_item(network_client_mutex, request)?;
    commit_prepared_network_draft_item(runtime_store, network_client_mutex, prepared)
}

pub fn validate_network_draft_item(
    runtime_store: &DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    request: &AddNetworkDraftItemRequest,
) -> Result<(), ApiError> {
    let server_url = {
        let network_client = lock_network_client(network_client_mutex);
        let draft = network_client
            .draft(&request.draft_id)
            .ok_or_else(|| validation::draft_not_found_error(&request.draft_id))?;
        if draft.is_submitting() {
            return Err(draft_submission_in_progress_error(&request.draft_id));
        }
        draft.server_url.clone()
    };
    let server_url = validation::validate_server_url(&server_url)?;
    let credentials =
        AuthCredentials::from_claim_code(&request.claim_code).map_err(map_auth_error)?;
    let key = NetworkDiskKey::new(server_url.to_string(), credentials.disk_id().to_string());
    let network_client = lock_network_client(network_client_mutex);
    uniqueness::ensure_unique_network_key(runtime_store, &network_client, &key, None)
}

pub fn prepare_network_draft_item(
    network_client_mutex: &Mutex<NetworkClientState>,
    request: AddNetworkDraftItemRequest,
) -> Result<PreparedNetworkDraftItem, ApiError> {
    let disk_name = validation::validate_disk_name(&request.disk_name)?.to_string();
    let server_url = {
        let network_client = lock_network_client(network_client_mutex);
        let draft = network_client
            .draft(&request.draft_id)
            .ok_or_else(|| validation::draft_not_found_error(&request.draft_id))?;
        if draft.is_submitting() {
            return Err(draft_submission_in_progress_error(&request.draft_id));
        }
        draft.server_url.clone()
    };

    let parsed_server_url = validation::validate_server_url(&server_url)?;
    // A draft session must remain upgradeable.  Submission reuses this exact
    // session; creating a second handshake here causes duplicate auth/open.
    let opened = session_ops::open_session(
        network_client_mutex,
        parsed_server_url,
        &request.claim_code,
        NetworkRuntimeConfig {
            compression_enabled: false,
        },
    )
    .map_err(map_auth_error)?;
    let key = NetworkDiskKey::new(server_url.clone(), opened.disk_id.clone());
    Ok(PreparedNetworkDraftItem {
        draft_id: request.draft_id,
        server_url,
        item: NetworkDraftItem {
            logical_session_id: opened.logical_session_id,
            key,
            disk_name,
            auth_material: request.claim_code,
            session: opened.session,
            metadata: opened.metadata,
        },
    })
}

pub fn commit_prepared_network_draft_item(
    runtime_store: &DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    prepared: PreparedNetworkDraftItem,
) -> Result<NetworkCreateDraftSnapshot, ApiError> {
    let logical_session_id = prepared.item.logical_session_id;
    let result = (|| {
        {
            let network_client = lock_network_client(network_client_mutex);
            uniqueness::ensure_unique_network_key(
                runtime_store,
                &network_client,
                &prepared.item.key,
                None,
            )?;
            uniqueness::ensure_unique_network_backend(
                &network_client,
                &prepared.server_url,
                &prepared.item.metadata.backend_id,
                None,
            )?;
        }
        ensure_draft_item_ready(network_client_mutex, &prepared.item).map_err(map_auth_error)?;
        let mut network_client = lock_network_client(network_client_mutex);
        uniqueness::ensure_unique_network_key(
            runtime_store,
            &network_client,
            &prepared.item.key,
            None,
        )?;
        uniqueness::ensure_unique_network_backend(
            &network_client,
            &prepared.server_url,
            &prepared.item.metadata.backend_id,
            None,
        )?;
        let draft = network_client
            .draft_mut(&prepared.draft_id)
            .ok_or_else(|| validation::draft_not_found_error(&prepared.draft_id))?;
        if draft.server_url != prepared.server_url {
            return Err(validation::draft_not_found_error(&prepared.draft_id));
        }
        if draft.is_submitting() {
            return Err(draft_submission_in_progress_error(&prepared.draft_id));
        }
        draft.insert_item(prepared.item);
        Ok(map_draft_snapshot(draft))
    })();
    if result.is_err() {
        session_ops::unregister_session(network_client_mutex, logical_session_id);
    }
    result
}

pub fn remove_network_draft_item(
    network_client_mutex: &Mutex<NetworkClientState>,
    request: RemoveNetworkDraftItemRequest,
) -> Result<NetworkCreateDraftSnapshot, ApiError> {
    let removed_item = {
        let mut network_client = lock_network_client(network_client_mutex);
        let draft = network_client
            .draft_mut(&request.draft_id)
            .ok_or_else(|| validation::draft_not_found_error(&request.draft_id))?;
        if draft.is_submitting() {
            return Err(draft_submission_in_progress_error(&request.draft_id));
        }
        draft
            .remove_item(&request.remote_disk_id)
            .ok_or_else(|| validation::draft_item_not_found_error(&request.remote_disk_id))?
    };
    session_ops::unregister_session(network_client_mutex, removed_item.logical_session_id);

    let network_client = lock_network_client(network_client_mutex);
    let draft = network_client
        .draft(&request.draft_id)
        .ok_or_else(|| validation::draft_not_found_error(&request.draft_id))?;
    Ok(map_draft_snapshot(draft))
}

pub fn prepare_network_draft_submission(
    network_client_mutex: &Mutex<NetworkClientState>,
    request: SubmitNetworkDraftRequest,
) -> Result<PreparedNetworkDraftSubmission, ApiError> {
    let draft = {
        let network_client = lock_network_client(network_client_mutex);
        let draft = network_client
            .draft(&request.draft_id)
            .ok_or_else(|| validation::draft_not_found_error(&request.draft_id))?;
        if draft.items.is_empty() {
            return Err(ApiError::new(
                "network-draft-empty",
                "当前没有可提交的网络盘",
                Some(request.draft_id.clone()),
            ));
        }
        if draft.is_submitting() {
            return Err(draft_submission_in_progress_error(&request.draft_id));
        }
        draft.clone()
    };
    let draft_revision = draft.revision();
    for item in draft.items.values() {
        validation::validate_server_url(&item.key.server_url)?;
    }
    {
        let mut network_client = lock_network_client(network_client_mutex);
        let draft = network_client
            .draft_mut(&request.draft_id)
            .ok_or_else(|| validation::draft_not_found_error(&request.draft_id))?;
        if !draft.begin_submission(draft_revision) {
            return Err(draft_submission_in_progress_error(&request.draft_id));
        }
    }

    Ok(PreparedNetworkDraftSubmission {
        draft,
        draft_revision,
    })
}

#[cfg(test)]
pub fn validate_network_draft_submission(
    runtime_store: &DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    draft_id: &str,
) -> Result<(), ApiError> {
    let network_client = lock_network_client(network_client_mutex);
    let draft = network_client
        .draft(draft_id)
        .ok_or_else(|| validation::draft_not_found_error(draft_id))?;
    if draft.items.is_empty() {
        return Err(ApiError::new(
            "network-draft-empty",
            "当前没有可提交的网络盘",
            Some(draft_id.to_string()),
        ));
    }
    if draft.is_submitting() {
        return Err(draft_submission_in_progress_error(draft_id));
    }
    if let Some(item_error) = collect_item_uniqueness_errors(
        runtime_store,
        &network_client,
        draft_id,
        draft.items.values(),
    )
    .into_iter()
    .next()
    {
        return Err(ApiError::new(
            item_error.error.code,
            item_error.error.message,
            item_error.error.detail,
        ));
    }
    Ok(())
}

pub fn collect_network_draft_item_errors(
    runtime_store: &DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    draft_id: &str,
) -> Result<Vec<NetworkDraftItemErrorSnapshot>, ApiError> {
    let network_client = lock_network_client(network_client_mutex);
    let draft = network_client
        .draft(draft_id)
        .ok_or_else(|| validation::draft_not_found_error(draft_id))?;
    if draft.items.is_empty() {
        return Err(ApiError::new(
            "network-draft-empty",
            "当前没有可提交的网络盘",
            Some(draft_id.to_string()),
        ));
    }
    if draft.is_submitting() {
        return Err(draft_submission_in_progress_error(draft_id));
    }

    Ok(collect_item_uniqueness_errors(
        runtime_store,
        &network_client,
        draft_id,
        draft.items.values(),
    ))
}

pub fn commit_prepared_network_draft_submission(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    prepared: PreparedNetworkDraftSubmission,
) -> Result<NetworkDraftSubmissionSnapshot, ApiError> {
    let PreparedNetworkDraftSubmission {
        draft,
        draft_revision,
    } = prepared;
    let mut promoted_items = Vec::with_capacity(draft.items.len());
    let mut temporary_sessions = Vec::new();
    let mut item_errors = Vec::new();
    for item in draft.items.values() {
        let mut promoted = item.clone();
        let result = if item.session.is_closed() || item.session.is_terminal() {
            let previous_logical_id = item.logical_session_id;
            session_ops::unregister_session(network_client_mutex, previous_logical_id);
            let server_url = match validation::validate_server_url(&item.key.server_url) {
                Ok(server_url) => server_url,
                Err(error) => {
                    item_errors.push(NetworkDraftItemErrorSnapshot {
                        remote_disk_id: item.key.remote_disk_id.clone(),
                        error: map_api_error_snapshot(&error),
                    });
                    promoted_items.push(promoted);
                    continue;
                }
            };
            match session_ops::open_session(
                network_client_mutex,
                server_url,
                &item.auth_material,
                NetworkRuntimeConfig {
                    compression_enabled: false,
                },
            ) {
                Ok(opened) if opened.disk_id == item.key.remote_disk_id => {
                    promoted.logical_session_id = opened.logical_session_id;
                    promoted.session = opened.session;
                    promoted.metadata = opened.metadata;
                    temporary_sessions.push(opened.logical_session_id);
                    Ok(())
                }
                Ok(opened) => {
                    session_ops::unregister_session(
                        network_client_mutex,
                        opened.logical_session_id,
                    );
                    Err(NetworkClientError::InvalidState("network_disk_mismatch"))
                }
                Err(error) => Err(error),
            }
        } else {
            ensure_draft_item_ready(network_client_mutex, item)
        };
        if let Err(error) = result {
            item_errors.push(NetworkDraftItemErrorSnapshot {
                remote_disk_id: item.key.remote_disk_id.clone(),
                error: map_network_error_snapshot(&error),
            });
        }
        promoted_items.push(promoted);
    }
    if !item_errors.is_empty() {
        let connection_error = item_errors
            .iter()
            .find(|item| is_connection_error_code(&item.error.code))
            .map(|item| item.error.clone());
        let item_errors = item_errors
            .into_iter()
            .filter(|item| !is_connection_error_code(&item.error.code))
            .collect();
        cancel_draft_submission(network_client_mutex, &draft.draft_id, draft_revision);
        unregister_sessions(network_client_mutex, &temporary_sessions);
        return Ok(NetworkDraftSubmissionSnapshot {
            committed: false,
            connection_error,
            item_errors,
        });
    }
    let validation_result: Result<(), NetworkDraftSubmissionValidationError> = {
        let network_client = lock_network_client(network_client_mutex);
        let draft_is_current = network_client
            .draft(&draft.draft_id)
            .is_some_and(|current| {
                current.server_url == draft.server_url
                    && current.revision() == draft_revision
                    && current.submission_is_current(draft_revision)
            });
        if !draft_is_current {
            Err(NetworkDraftSubmissionValidationError::Draft(
                draft_changed_error(&draft.draft_id),
            ))
        } else {
            let item_errors = collect_item_uniqueness_errors(
                runtime_store,
                &network_client,
                &draft.draft_id,
                promoted_items.iter(),
            );
            if item_errors.is_empty() {
                Ok(())
            } else {
                Err(NetworkDraftSubmissionValidationError::ItemErrors(
                    item_errors,
                ))
            }
        }
    };
    if let Err(error) = validation_result {
        cancel_draft_submission(network_client_mutex, &draft.draft_id, draft_revision);
        unregister_sessions(network_client_mutex, &temporary_sessions);
        return match error {
            NetworkDraftSubmissionValidationError::ItemErrors(item_errors) => {
                Ok(NetworkDraftSubmissionSnapshot {
                    committed: false,
                    connection_error: None,
                    item_errors,
                })
            }
            NetworkDraftSubmissionValidationError::Draft(error) => Err(error),
        };
    }

    // Recheck immediately before persistence. The earlier pass can span a
    // reconnect transition while another draft item is being validated.
    let final_readiness_errors = promoted_items
        .iter()
        .filter_map(|item| {
            ensure_draft_item_ready(network_client_mutex, item)
                .err()
                .map(|error| NetworkDraftItemErrorSnapshot {
                    remote_disk_id: item.key.remote_disk_id.clone(),
                    error: map_network_error_snapshot(&error),
                })
        })
        .collect::<Vec<_>>();
    if !final_readiness_errors.is_empty() {
        let connection_error = final_readiness_errors
            .iter()
            .find(|item| is_connection_error_code(&item.error.code))
            .map(|item| item.error.clone());
        let item_errors = final_readiness_errors
            .into_iter()
            .filter(|item| !is_connection_error_code(&item.error.code))
            .collect();
        cancel_draft_submission(network_client_mutex, &draft.draft_id, draft_revision);
        unregister_sessions(network_client_mutex, &temporary_sessions);
        return Ok(NetworkDraftSubmissionSnapshot {
            committed: false,
            connection_error,
            item_errors,
        });
    }

    let mut inserted_local_disk_ids = Vec::new();
    for item in &promoted_items {
        let local_disk_id = runtime_store.allocate_local_disk_id();
        let mut runtime = DiskRuntime::new_network(
            local_disk_id.clone(),
            item.disk_name.clone(),
            false,
            draft.server_url.clone(),
            item.key.remote_disk_id.clone(),
            item.auth_material.clone(),
            item.metadata.disk_size_bytes,
            false,
            false,
            false,
            0,
            item.metadata.read_only,
        );
        runtime.set_network_unmounted(item.metadata.disk_size_bytes, item.metadata.read_only);
        runtime_store.insert_runtime(runtime);
        inserted_local_disk_ids.push(local_disk_id);
    }

    if let Err(error) = persistence_service::save_client_state(backend, runtime_store) {
        for local_disk_id in inserted_local_disk_ids.iter().rev() {
            let _ = runtime_store.remove_runtime(local_disk_id);
        }
        cancel_draft_submission(network_client_mutex, &draft.draft_id, draft_revision);
        unregister_sessions(network_client_mutex, &temporary_sessions);
        return Err(error);
    }

    {
        let mut network_client = lock_network_client(network_client_mutex);
        let submission_is_current = network_client
            .draft(&draft.draft_id)
            .is_some_and(|current| current.submission_is_current(draft_revision));
        if !submission_is_current {
            drop(network_client);
            for local_disk_id in inserted_local_disk_ids.iter().rev() {
                let _ = runtime_store.remove_runtime(local_disk_id);
            }
            let _ = persistence_service::save_client_state(backend, runtime_store);
            unregister_sessions(network_client_mutex, &temporary_sessions);
            return Err(draft_changed_error(&draft.draft_id));
        }
        network_client
            .remove_draft(&draft.draft_id)
            .expect("validated draft should still exist");
        for item in promoted_items {
            network_client.insert_opened_session(OpenedNetworkDiskSession {
                logical_session_id: item.logical_session_id,
                key: item.key,
                session: item.session,
                metadata: item.metadata,
            });
        }
    }
    Ok(NetworkDraftSubmissionSnapshot {
        committed: true,
        connection_error: None,
        item_errors: Vec::new(),
    })
}

fn cancel_draft_submission(
    network_client_mutex: &Mutex<NetworkClientState>,
    draft_id: &str,
    draft_revision: u64,
) {
    let mut network_client = lock_network_client(network_client_mutex);
    if let Some(draft) = network_client.draft_mut(draft_id) {
        draft.cancel_submission(draft_revision);
    }
}

fn draft_changed_error(draft_id: &str) -> ApiError {
    ApiError::new(
        "network-draft-changed",
        "网络盘草稿已发生变化，请重新提交",
        Some(draft_id.to_string()),
    )
}

fn draft_submission_in_progress_error(draft_id: &str) -> ApiError {
    ApiError::new(
        "network-draft-submitting",
        "网络盘草稿正在提交",
        Some(draft_id.to_string()),
    )
}

fn unregister_sessions(
    network_client_mutex: &Mutex<NetworkClientState>,
    logical_session_ids: &[LogicalSessionId],
) {
    for logical_session_id in logical_session_ids {
        session_ops::unregister_session(network_client_mutex, *logical_session_id);
    }
}

fn ensure_draft_item_ready(
    network_client_mutex: &Mutex<NetworkClientState>,
    item: &NetworkDraftItem,
) -> Result<(), NetworkClientError> {
    if item.session.runtime().is_some() {
        session_ops::ensure_session_ready(network_client_mutex, item.logical_session_id)
    } else {
        item.session.try_ensure_usable()
    }
}

fn collect_item_uniqueness_errors<'a, I>(
    runtime_store: &DiskRuntimeStore,
    network_client: &NetworkClientState,
    draft_id: &str,
    items: I,
) -> Vec<NetworkDraftItemErrorSnapshot>
where
    I: IntoIterator<Item = &'a NetworkDraftItem>,
{
    let items = items.into_iter().collect::<Vec<_>>();
    let mut errors = Vec::new();
    for (index, item) in items.iter().enumerate() {
        let mut error = uniqueness::ensure_unique_network_key(
            runtime_store,
            network_client,
            &item.key,
            Some(draft_id),
        )
        .err();
        if error.is_none() {
            error = uniqueness::ensure_unique_network_backend(
                network_client,
                &item.key.server_url,
                &item.metadata.backend_id,
                Some(draft_id),
            )
            .err();
        }
        if error.is_none()
            && items
                .iter()
                .enumerate()
                .any(|(candidate_index, candidate)| {
                    candidate_index != index
                        && candidate.key.server_url == item.key.server_url
                        && candidate.metadata.backend_id == item.metadata.backend_id
                })
        {
            error = Some(ApiError::new(
                "network-backend-conflict",
                "网络盘后端冲突",
                Some(item.key.remote_disk_id.clone()),
            ));
        }
        if let Some(error) = error {
            errors.push(NetworkDraftItemErrorSnapshot {
                remote_disk_id: item.key.remote_disk_id.clone(),
                error: map_api_error_snapshot(&error),
            });
        }
    }
    errors
}

fn map_api_error_snapshot(error: &ApiError) -> NetworkDraftErrorSnapshot {
    NetworkDraftErrorSnapshot {
        code: error.code.clone(),
        message: error.message.clone(),
        detail: error.detail.clone(),
    }
}

fn map_network_error_snapshot(error: &NetworkClientError) -> NetworkDraftErrorSnapshot {
    let (code, message) = match error {
        NetworkClientError::UnauthorizedDisk { .. } => ("network-auth-failed", "认证失败"),
        NetworkClientError::OpenRejected => ("network-session-open-failed", "会话打开失败"),
        NetworkClientError::InvalidState("network_disk_mismatch") => {
            ("network-disk-mismatch", "认证材料与网络盘不匹配")
        }
        NetworkClientError::SessionUnavailable => {
            ("network-session-unavailable", "网络连接或会话已经失效")
        }
        NetworkClientError::Transport(_) => ("network-connect-failed", "网络连接失败"),
        NetworkClientError::Protocol(_) => ("network-protocol-failed", "协议处理失败"),
        _ => ("network-session-unavailable", "网络连接或会话已经失效"),
    };
    NetworkDraftErrorSnapshot {
        code: code.to_string(),
        message: message.to_string(),
        detail: Some(error.to_string()),
    }
}

fn is_connection_error_code(code: &str) -> bool {
    matches!(
        code,
        "network-connect-failed" | "network-session-unavailable"
    )
}

pub fn dispose_network_draft(
    network_client_mutex: &Mutex<NetworkClientState>,
    request: DisposeNetworkDraftRequest,
) -> Result<(), ApiError> {
    let draft = {
        let mut network_client = lock_network_client(network_client_mutex);
        if network_client
            .draft(&request.draft_id)
            .is_some_and(NetworkCreateDraft::is_submitting)
        {
            return Err(draft_submission_in_progress_error(&request.draft_id));
        }
        network_client
            .remove_draft(&request.draft_id)
            .ok_or_else(|| validation::draft_not_found_error(&request.draft_id))?
    };

    for item in draft.items.into_values() {
        session_ops::unregister_session(network_client_mutex, item.logical_session_id);
    }
    if let Ok(server_url) = validation::validate_server_url(&draft.server_url) {
        session_ops::release_endpoint_if_idle(network_client_mutex, &server_url);
    }
    Ok(())
}

fn map_draft_snapshot(draft: &NetworkCreateDraft) -> NetworkCreateDraftSnapshot {
    NetworkCreateDraftSnapshot {
        draft_id: draft.draft_id.clone(),
        server_url: draft.server_url.clone(),
        items: draft
            .items
            .values()
            .map(|item| NetworkDraftItemSnapshot {
                disk_name: item.disk_name.clone(),
                server_url: item.key.server_url.clone(),
                remote_disk_id: item.key.remote_disk_id.clone(),
                capacity_bytes: item.metadata.disk_size_bytes,
                read_only: item.metadata.read_only,
            })
            .collect(),
    }
}

fn map_connect_error(error: NetworkClientError) -> ApiError {
    ApiError::new(
        "network-connect-failed",
        "测试连接失败",
        Some(error.to_string()),
    )
}

fn map_auth_error(error: NetworkClientError) -> ApiError {
    let (code, message) = match &error {
        NetworkClientError::UnauthorizedDisk { .. } => ("network-auth-failed", "认证失败"),
        NetworkClientError::OpenRejected | NetworkClientError::InvalidState("session_open") => {
            ("network-session-open-failed", "会话打开失败")
        }
        NetworkClientError::SessionUnavailable => {
            ("network-session-unavailable", "网络连接或会话已经失效")
        }
        NetworkClientError::Transport(_) => ("network-connect-failed", "网络连接失败"),
        NetworkClientError::InvalidState("network_disk_mismatch") => {
            ("network-disk-mismatch", "认证材料与网络盘不匹配")
        }
        NetworkClientError::Protocol(_) => ("network-protocol-failed", "协议处理失败"),
        _ => ("network-auth-failed", "认证失败"),
    };
    ApiError::new(code, message, Some(error.to_string()))
}

#[cfg(test)]
#[path = "draft_flow_test.rs"]
mod tests;
