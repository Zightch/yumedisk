//! Draft submission lifecycle: validate, prepare, commit and cancel.

use super::super::lock_network_client;
use super::super::session_ops;
use super::super::validation;
use super::errors::draft_changed_error;
use super::errors::draft_submission_in_progress_error;
use super::errors::is_connection_error_code;
use super::errors::map_api_error_snapshot;
use super::errors::map_network_error_snapshot;
use super::item::collect_item_uniqueness_errors;
use super::item::ensure_draft_item_ready;
use super::*;
use crate::api_error::ApiError;
use crate::backend::persistence_service;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::OpenedNetworkDiskSession;
use backend_rust::BackendContext;
use network_core::client::LogicalSessionId;
use network_core::config::NetworkRuntimeConfig;
use std::sync::Mutex;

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
                Ok(opened) => {
                    promoted.logical_session_id = opened.logical_session_id;
                    promoted.session = opened.session;
                    promoted.metadata = opened.metadata;
                    temporary_sessions.push(opened.logical_session_id);
                    Ok(())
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

pub(super) fn cancel_draft_submission(
    network_client_mutex: &Mutex<NetworkClientState>,
    draft_id: &str,
    draft_revision: u64,
) {
    let mut network_client = lock_network_client(network_client_mutex);
    if let Some(draft) = network_client.draft_mut(draft_id) {
        draft.cancel_submission(draft_revision);
    }
}

pub(super) fn unregister_sessions(
    network_client_mutex: &Mutex<NetworkClientState>,
    logical_session_ids: &[LogicalSessionId],
) {
    for logical_session_id in logical_session_ids {
        session_ops::unregister_session(network_client_mutex, *logical_session_id);
    }
}
