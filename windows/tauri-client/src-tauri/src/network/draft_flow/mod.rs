//! Network disk draft flow: staged creation, item staging and submission.
//!
//! A draft is built up incrementally from resolved remote entries and only
//! becomes mounted runtimes once the submission is committed.

use crate::api_error::ApiError;
use crate::state::network_client::NetworkCreateDraft;
use crate::state::network_client::NetworkDraftItem;
use serde::Deserialize;
use serde::Serialize;

mod draft;
mod entry;
mod errors;
mod item;
mod submit;

#[cfg(test)]
mod tests;

pub use self::draft::create_network_draft;
pub use self::draft::dispose_network_draft;
pub use self::entry::add_network_draft_item;
pub use self::entry::submit_network_draft;
pub use self::item::commit_prepared_network_draft_item;
pub use self::item::prepare_network_draft_item;
pub use self::item::remove_network_draft_item;
pub use self::item::validate_network_draft_item;
pub use self::submit::collect_network_draft_item_errors;
pub use self::submit::commit_prepared_network_draft_submission;
pub use self::submit::prepare_network_draft_submission;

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
    pub(super) draft_id: String,
    pub(super) server_url: String,
    pub(super) item: NetworkDraftItem,
}

#[derive(Debug)]
pub struct PreparedNetworkDraftSubmission {
    pub(super) draft: NetworkCreateDraft,
    pub(super) draft_revision: u64,
}

pub(super) enum NetworkDraftSubmissionValidationError {
    Draft(ApiError),
    ItemErrors(Vec<NetworkDraftItemErrorSnapshot>),
}
