//! Draft submission lifecycle: validate, prepare, commit and cancel.

use super::super::handover;
use super::super::handover::ExistingHandoverSession;
use super::super::handover::HandoverError;
use super::super::lock_network_client;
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
use crate::disk::NewNetworkRuntimeSpec;
use crate::disk::commit_network_runtimes;
use crate::disk::remove_network_runtimes_and_persist;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::OpenedNetworkDiskSession;
use host_runtime::session::SessionSlot;
use std::sync::Mutex;

/// 在持有目录锁之前打开候选会话。未提交时只关闭本次重建的会话。
pub(super) struct Submission<'a> {
    network: &'a Mutex<NetworkClientState>,
    draft: NetworkCreateDraft,
    promoted_items: Vec<NetworkDraftItem>,
    temporary_sessions: Vec<network_core::DiskSession>,
    committed: bool,
}

impl Drop for Submission<'_> {
    fn drop(&mut self) {
        if self.committed {
            return;
        }
        let mut network = lock_network_client(self.network);
        if let Some(current) = network.draft_mut(&self.draft.draft_id) {
            current.cancel_submission(self.draft.revision());
        }
        drop(network);
        handover::close_session_handles(&self.temporary_sessions);
    }
}

fn submission_errors(errors: Vec<NetworkDraftItemErrorSnapshot>) -> NetworkDraftSubmissionSnapshot {
    let connection_error = errors
        .iter()
        .find(|item| is_connection_error_code(&item.error.code))
        .map(|item| item.error.clone());
    NetworkDraftSubmissionSnapshot {
        committed: false,
        connection_error,
        item_errors: errors
            .into_iter()
            .filter(|item| !is_connection_error_code(&item.error.code))
            .collect(),
    }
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

pub(super) fn submit_with(
    network: &Mutex<NetworkClientState>,
    request: SubmitNetworkDraftRequest,
    commit: impl FnOnce(&mut Submission<'_>) -> Result<NetworkDraftSubmissionSnapshot, ApiError>,
) -> Result<NetworkDraftSubmissionSnapshot, ApiError> {
    let mut client = lock_network_client(network);
    let draft = client
        .draft_mut(&request.draft_id)
        .ok_or_else(|| validation::draft_not_found_error(&request.draft_id))?;
    if draft.items.is_empty() {
        return Err(ApiError::new(
            "network-draft-empty",
            "当前没有可提交的网络盘",
            Some(request.draft_id),
        ));
    }
    if !draft.begin_submission(draft.revision()) {
        return Err(draft_submission_in_progress_error(&request.draft_id));
    }
    let draft = draft.clone();
    drop(client);
    let mut submission = Submission {
        network,
        draft,
        promoted_items: Vec::new(),
        temporary_sessions: Vec::new(),
        committed: false,
    };
    if let Some(errors) = submission.resolve() {
        return Ok(errors);
    }
    // commit 返回时调用方已经释放目录锁，失败清理可以在锁外关闭临时会话。
    commit(&mut submission)
}

impl Submission<'_> {
    fn resolve(&mut self) -> Option<NetworkDraftSubmissionSnapshot> {
        let network_client_mutex = self.network;
        let draft = &self.draft;
        let mut item_errors = Vec::new();
        for item in draft.items.values() {
            let server_url = match validation::validate_server_url(&item.key.server_url) {
                Ok(server_url) => server_url,
                Err(error) => {
                    item_errors.push(NetworkDraftItemErrorSnapshot {
                        remote_disk_id: item.key.remote_disk_id.clone(),
                        error: map_api_error_snapshot(&error),
                    });
                    continue;
                }
            };
            let existing = ExistingHandoverSession {
                logical_session_id: item.logical_session_id,
                session: item.session.clone(),
                metadata: item.metadata,
                compact: item.compact.clone(),
            };
            let prepared = match handover::reuse_or_rebuild_for_handover(
                network_client_mutex,
                &server_url,
                &item.key.remote_disk_id,
                &item.auth_material,
                false,
                existing,
            ) {
                Ok(prepared) => prepared,
                Err(HandoverError::Open(error)) | Err(HandoverError::Unusable(error)) => {
                    item_errors.push(NetworkDraftItemErrorSnapshot {
                        remote_disk_id: item.key.remote_disk_id.clone(),
                        error: map_network_error_snapshot(&error),
                    });
                    continue;
                }
            };
            if prepared.is_created() {
                self.temporary_sessions.push(prepared.session.clone());
            }
            let mut promoted = item.clone();
            promoted.logical_session_id = prepared.logical_session_id;
            promoted.session = prepared.session;
            promoted.metadata = prepared.metadata;
            promoted.compact = prepared.compact;
            self.promoted_items.push(promoted);
        }
        (!item_errors.is_empty()).then(|| submission_errors(item_errors))
    }

    pub(super) fn commit(
        &mut self,
        backend: &SessionSlot,
        runtime_store: &mut DiskRuntimeStore,
    ) -> Result<NetworkDraftSubmissionSnapshot, ApiError> {
        let draft = &self.draft;
        let draft_revision = draft.revision();
        let network_client_mutex = self.network;
        let promoted_items = std::mem::take(&mut self.promoted_items);
        let errors = {
            let client = lock_network_client(network_client_mutex);
            if !client
                .draft(&draft.draft_id)
                .is_some_and(|d| d.submission_is_current(draft_revision))
            {
                return Err(draft_changed_error(&draft.draft_id));
            }
            collect_item_uniqueness_errors(
                runtime_store,
                &client,
                &draft.draft_id,
                promoted_items.iter(),
            )
        };
        if !errors.is_empty() {
            return Ok(submission_errors(errors));
        }

        // 逐项准备期间可能发生重连，持久化前要检查整批会话。
        let final_readiness_errors = promoted_items
            .iter()
            .filter_map(|item| {
                ensure_draft_item_ready(item)
                    .err()
                    .map(|error| NetworkDraftItemErrorSnapshot {
                        remote_disk_id: item.key.remote_disk_id.clone(),
                        error: map_network_error_snapshot(&error),
                    })
            })
            .collect::<Vec<_>>();
        if !final_readiness_errors.is_empty() {
            return Ok(submission_errors(final_readiness_errors));
        }

        let runtime_specs = promoted_items
            .iter()
            .map(|item| NewNetworkRuntimeSpec {
                disk_name: item.disk_name.clone(),
                server_url: draft.server_url.clone(),
                remote_disk_id: item.key.remote_disk_id.clone(),
                auth_material: item.auth_material.clone(),
                metadata: item.metadata,
            })
            .collect();
        let inserted_local_disk_ids =
            commit_network_runtimes(backend, runtime_store, runtime_specs)?;
        {
            let mut network_client = lock_network_client(network_client_mutex);
            let submission_is_current = network_client
                .draft(&draft.draft_id)
                .is_some_and(|current| current.submission_is_current(draft_revision));
            if !submission_is_current {
                drop(network_client);
                remove_network_runtimes_and_persist(
                    backend,
                    runtime_store,
                    &inserted_local_disk_ids,
                )?;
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
                    compact: item.compact,
                });
            }
        }
        self.committed = true;
        Ok(NetworkDraftSubmissionSnapshot {
            committed: true,
            connection_error: None,
            item_errors: Vec::new(),
        })
    }
}
