use std::sync::Mutex;

use backend_rust::BackendContext;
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
    let prepared = prepare_network_draft_item(network_client_mutex, request)?;
    commit_prepared_network_draft_item(runtime_store, network_client_mutex, prepared)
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
        draft.server_url.clone()
    };

    let parsed_server_url = validation::validate_server_url(&server_url)?;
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
        let mut network_client = lock_network_client(network_client_mutex);
        if prepared.item.session.is_closed() {
            return Err(ApiError::new(
                "network-session-terminal",
                "网络盘会话已经失效",
                Some(prepared.item.key.remote_disk_id.clone()),
            ));
        }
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

pub fn submit_network_draft(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    request: SubmitNetworkDraftRequest,
) -> Result<(), ApiError> {
    let draft = {
        let mut network_client = lock_network_client(network_client_mutex);
        {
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
            for item in draft.items.values() {
                uniqueness::ensure_unique_network_key(
                    runtime_store,
                    &network_client,
                    &item.key,
                    Some(request.draft_id.as_str()),
                )?;
                uniqueness::ensure_unique_network_backend(
                    &network_client,
                    &draft.server_url,
                    &item.metadata.backend_id,
                    Some(request.draft_id.as_str()),
                )?;
            }
        }
        network_client
            .remove_draft(&request.draft_id)
            .expect("validated draft should still exist")
    };

    let mut inserted_local_disk_ids = Vec::new();
    for item in draft.items.values() {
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
        lock_network_client(network_client_mutex).insert_draft(draft);
        return Err(error);
    }

    {
        let mut network_client = lock_network_client(network_client_mutex);
        for item in draft.items.into_values() {
            network_client.insert_opened_session(OpenedNetworkDiskSession {
                logical_session_id: item.logical_session_id,
                key: item.key,
                session: item.session,
                metadata: item.metadata,
            });
        }
    }

    Ok(())
}

pub fn dispose_network_draft(
    network_client_mutex: &Mutex<NetworkClientState>,
    request: DisposeNetworkDraftRequest,
) -> Result<(), ApiError> {
    let draft = {
        let mut network_client = lock_network_client(network_client_mutex);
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
    ApiError::new("network-auth-failed", "认证失败", Some(error.to_string()))
}

#[cfg(test)]
#[path = "draft_flow_test.rs"]
mod tests;
