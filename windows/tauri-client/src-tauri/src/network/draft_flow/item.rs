//! Draft item lifecycle: add, validate, prepare, commit and remove.

use super::super::lock_network_client;
use super::super::session_ops;
use super::super::uniqueness;
use super::super::validation;
use super::draft::map_auth_error;
use super::draft::map_draft_snapshot;
use super::errors::draft_submission_in_progress_error;
use super::errors::map_api_error_snapshot;
use super::*;
use crate::api_error::ApiError;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkDiskKey;
use crate::state::network_client::NetworkDraftItem;
use network_core::client::AuthCredentials;
use network_core::client::NetworkClientError;
use network_core::config::NetworkRuntimeConfig;
use std::sync::Mutex;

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

pub(super) fn ensure_draft_item_ready(
    network_client_mutex: &Mutex<NetworkClientState>,
    item: &NetworkDraftItem,
) -> Result<(), NetworkClientError> {
    if item.session.runtime().is_some() {
        session_ops::ensure_session_ready(network_client_mutex, item.logical_session_id)
    } else {
        item.session.try_ensure_usable()
    }
}

pub(super) fn collect_item_uniqueness_errors<'a, I>(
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
