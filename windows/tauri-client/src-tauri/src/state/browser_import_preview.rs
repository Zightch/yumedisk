use compact::CompactSession;
use network_core::DiskSession;
use network_core::LogicalSessionId;
use network_core::SessionMetadata;
use serde::Serialize;
use std::sync::Arc;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct BrowserImportPreviewResolvedItemData {
    pub display_name: String,
    pub server_url: String,
    pub claim_code: String,
    pub received_at_ms: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize)]
#[serde(rename_all = "camelCase")]
pub enum BrowserImportPreviewPreparePhase {
    Preparing,
    Ready,
    Failed,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct BrowserImportPreviewStackItem {
    pub preview_id: u64,
    pub display_name: String,
    pub server_url: String,
    pub claim_code: String,
    pub received_at_ms: u64,
    pub prepare_phase: BrowserImportPreviewPreparePhase,
    pub capacity_bytes: Option<u64>,
    pub read_only: Option<bool>,
    pub error_text: Option<String>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct BrowserImportPreviewStackSnapshot {
    pub entries: Vec<BrowserImportPreviewStackItem>,
}

impl BrowserImportPreviewStackSnapshot {
    pub fn empty() -> Self {
        Self {
            entries: Vec::new(),
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct BrowserImportPreviewPrepareTask {
    pub preview_id: u64,
    pub server_url: String,
    pub claim_code: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum DismissBrowserImportPreviewError {
    EmptyStack,
    PreviewNotFound {
        preview_id: u64,
    },
    PreviewNotTop {
        preview_id: u64,
        top_preview_id: u64,
    },
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ConfirmBrowserImportPreviewError {
    EmptyStack,
    PreviewNotFound {
        preview_id: u64,
    },
    PreviewNotTop {
        preview_id: u64,
        top_preview_id: u64,
    },
    PreviewPreparing {
        preview_id: u64,
    },
    PreviewFailed {
        preview_id: u64,
    },
}

#[derive(Debug)]
pub struct BrowserImportPreviewPresentationUpdate {
    pub snapshot: BrowserImportPreviewStackSnapshot,
    pub next_prepare_task: Option<BrowserImportPreviewPrepareTask>,
}

#[derive(Debug)]
pub enum BrowserImportPreviewCleanupPlan {
    None,
    Session {
        logical_session_id: LogicalSessionId,
        session: DiskSession,
    },
}

#[derive(Debug)]
pub struct BrowserImportPreviewDismissOutcome {
    pub update: BrowserImportPreviewPresentationUpdate,
    pub cleanup: BrowserImportPreviewCleanupPlan,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BrowserImportPreviewPrepareStoreResult {
    Stored,
    Discarded,
}

#[derive(Debug)]
pub struct BrowserImportPreviewPrepareSuccessOutcome {
    pub update: BrowserImportPreviewPresentationUpdate,
    pub store_result: BrowserImportPreviewPrepareStoreResult,
    pub discarded_session: Option<DiskSession>,
    pub discarded_logical_session_id: Option<LogicalSessionId>,
}

#[derive(Debug, Clone)]
pub struct BrowserImportPreviewPreparedSelection {
    pub display_name: String,
    pub server_url: String,
    pub claim_code: String,
    pub remote_disk_id: String,
    pub logical_session_id: LogicalSessionId,
    pub session: DiskSession,
    pub metadata: SessionMetadata,
    pub compact: Arc<CompactSession>,
}

#[derive(Debug, Default)]
pub struct BrowserImportPreviewState {
    next_activation_sequence: u64,
    next_preview_id: u64,
    inflight_prepare_preview_id: Option<u64>,
    entries: Vec<BrowserImportPreviewEntry>,
}

#[derive(Debug)]
struct BrowserImportPreviewEntry {
    activation_sequence: u64,
    preview_id: u64,
    display_name: String,
    server_url: String,
    claim_code: String,
    received_at_ms: u64,
    visible: bool,
    phase: BrowserImportPreviewEntryPhase,
    prepared: Option<PreparedBrowserImportPreviewEntry>,
    error_text: Option<String>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum BrowserImportPreviewEntryPhase {
    Pending,
    Preparing,
    Ready,
    Failed,
}

#[derive(Debug)]
struct PreparedBrowserImportPreviewEntry {
    remote_disk_id: String,
    logical_session_id: LogicalSessionId,
    session: DiskSession,
    metadata: SessionMetadata,
    compact: Arc<CompactSession>,
}

impl BrowserImportPreviewState {
    pub fn reserve_activation_sequence(&mut self) -> u64 {
        let sequence = self.next_activation_sequence;
        self.next_activation_sequence = self.next_activation_sequence.saturating_add(1);
        sequence
    }

    pub fn insert_resolved(
        &mut self,
        activation_sequence: u64,
        preview: BrowserImportPreviewResolvedItemData,
    ) {
        let preview_id = self.next_preview_id;
        self.next_preview_id = self.next_preview_id.saturating_add(1);
        let entry = BrowserImportPreviewEntry {
            activation_sequence,
            preview_id,
            display_name: preview.display_name,
            server_url: preview.server_url,
            claim_code: preview.claim_code,
            received_at_ms: preview.received_at_ms,
            visible: false,
            phase: BrowserImportPreviewEntryPhase::Pending,
            prepared: None,
            error_text: None,
        };
        let insert_at = self
            .entries
            .iter()
            .position(|candidate| candidate.activation_sequence > activation_sequence)
            .unwrap_or(self.entries.len());
        self.entries.insert(insert_at, entry);
    }

    pub fn sync_presentation(&mut self) -> BrowserImportPreviewPresentationUpdate {
        let next_prepare_task = self.begin_next_prepare_if_possible();
        BrowserImportPreviewPresentationUpdate {
            snapshot: self.snapshot(),
            next_prepare_task,
        }
    }

    pub fn dismiss_top(
        &mut self,
        preview_id: u64,
    ) -> Result<BrowserImportPreviewDismissOutcome, DismissBrowserImportPreviewError> {
        let index = self
            .validate_top_visible_index(preview_id)
            .map_err(map_top_validation_to_dismiss_error)?;
        let entry = self.entries.remove(index);
        if self.inflight_prepare_preview_id == Some(preview_id) {
            self.inflight_prepare_preview_id = None;
        }

        let cleanup = match entry.phase {
            BrowserImportPreviewEntryPhase::Preparing => BrowserImportPreviewCleanupPlan::None,
            BrowserImportPreviewEntryPhase::Ready => {
                let prepared = entry
                    .prepared
                    .expect("prepared preview should contain a session");
                BrowserImportPreviewCleanupPlan::Session {
                    logical_session_id: prepared.logical_session_id,
                    session: prepared.session,
                }
            }
            BrowserImportPreviewEntryPhase::Pending | BrowserImportPreviewEntryPhase::Failed => {
                BrowserImportPreviewCleanupPlan::None
            }
        };

        Ok(BrowserImportPreviewDismissOutcome {
            update: self.sync_presentation(),
            cleanup,
        })
    }

    pub fn complete_prepare_success(
        &mut self,
        preview_id: u64,
        remote_disk_id: String,
        logical_session_id: LogicalSessionId,
        session: DiskSession,
        metadata: SessionMetadata,
        compact: Arc<CompactSession>,
    ) -> BrowserImportPreviewPrepareSuccessOutcome {
        if self.inflight_prepare_preview_id == Some(preview_id) {
            self.inflight_prepare_preview_id = None;
        }

        let (store_result, discarded_session) = if let Some(entry) = self.entry_mut(preview_id) {
            entry.phase = BrowserImportPreviewEntryPhase::Ready;
            entry.prepared = Some(PreparedBrowserImportPreviewEntry {
                remote_disk_id,
                logical_session_id,
                session,
                metadata,
                compact,
            });
            entry.error_text = None;
            (BrowserImportPreviewPrepareStoreResult::Stored, None)
        } else {
            (
                BrowserImportPreviewPrepareStoreResult::Discarded,
                Some(session),
            )
        };

        BrowserImportPreviewPrepareSuccessOutcome {
            update: self.sync_presentation(),
            store_result,
            discarded_session,
            discarded_logical_session_id: (store_result
                == BrowserImportPreviewPrepareStoreResult::Discarded)
                .then_some(logical_session_id),
        }
    }

    pub fn complete_prepare_failure(
        &mut self,
        preview_id: u64,
        error_text: String,
    ) -> BrowserImportPreviewPresentationUpdate {
        if self.inflight_prepare_preview_id == Some(preview_id) {
            self.inflight_prepare_preview_id = None;
        }

        if let Some(entry) = self.entry_mut(preview_id) {
            entry.phase = BrowserImportPreviewEntryPhase::Failed;
            entry.prepared = None;
            entry.error_text = Some(error_text);
        }

        self.sync_presentation()
    }

    pub fn select_top_for_confirm(
        &self,
        preview_id: u64,
    ) -> Result<BrowserImportPreviewPreparedSelection, ConfirmBrowserImportPreviewError> {
        let index = self
            .validate_top_visible_index(preview_id)
            .map_err(map_top_validation_to_confirm_error)?;
        let entry = &self.entries[index];

        match entry.phase {
            BrowserImportPreviewEntryPhase::Pending | BrowserImportPreviewEntryPhase::Preparing => {
                Err(ConfirmBrowserImportPreviewError::PreviewPreparing { preview_id })
            }
            BrowserImportPreviewEntryPhase::Failed => {
                Err(ConfirmBrowserImportPreviewError::PreviewFailed { preview_id })
            }
            BrowserImportPreviewEntryPhase::Ready => {
                let prepared = entry
                    .prepared
                    .as_ref()
                    .expect("prepared preview should contain a session");
                Ok(BrowserImportPreviewPreparedSelection {
                    display_name: entry.display_name.clone(),
                    server_url: entry.server_url.clone(),
                    claim_code: entry.claim_code.clone(),
                    remote_disk_id: prepared.remote_disk_id.clone(),
                    logical_session_id: prepared.logical_session_id,
                    session: prepared.session.clone(),
                    metadata: prepared.metadata,
                    compact: prepared.compact.clone(),
                })
            }
        }
    }

    pub fn finish_confirm_success(
        &mut self,
        preview_id: u64,
    ) -> Result<BrowserImportPreviewPresentationUpdate, ConfirmBrowserImportPreviewError> {
        let index = self
            .validate_top_visible_index(preview_id)
            .map_err(map_top_validation_to_confirm_error)?;
        match self.entries[index].phase {
            BrowserImportPreviewEntryPhase::Pending | BrowserImportPreviewEntryPhase::Preparing => {
                return Err(ConfirmBrowserImportPreviewError::PreviewPreparing { preview_id });
            }
            BrowserImportPreviewEntryPhase::Failed => {
                return Err(ConfirmBrowserImportPreviewError::PreviewFailed { preview_id });
            }
            BrowserImportPreviewEntryPhase::Ready => {}
        }

        self.entries.remove(index);
        if self.inflight_prepare_preview_id == Some(preview_id) {
            self.inflight_prepare_preview_id = None;
        }

        Ok(self.sync_presentation())
    }

    pub fn set_error_text(&mut self, preview_id: u64, error_text: Option<String>) -> bool {
        let Some(entry) = self.entry_mut(preview_id) else {
            return false;
        };
        entry.error_text = error_text;
        true
    }

    pub fn snapshot(&self) -> BrowserImportPreviewStackSnapshot {
        BrowserImportPreviewStackSnapshot {
            entries: self
                .entries
                .iter()
                .filter(|entry| entry.visible)
                .map(BrowserImportPreviewEntry::snapshot_item)
                .collect(),
        }
    }

    fn begin_next_prepare_if_possible(&mut self) -> Option<BrowserImportPreviewPrepareTask> {
        if self.inflight_prepare_preview_id.is_some() {
            return None;
        }

        self.reveal_next_hidden_if_needed();
        self.begin_visible_top_prepare_if_pending()
    }

    fn reveal_next_hidden_if_needed(&mut self) {
        if self.top_visible_index().is_some() {
            return;
        }

        if let Some(index) = self.find_hidden_index_to_reveal() {
            self.entries[index].visible = true;
        }
    }

    fn begin_visible_top_prepare_if_pending(&mut self) -> Option<BrowserImportPreviewPrepareTask> {
        let top_index = self.top_visible_index()?;
        let top_entry = &mut self.entries[top_index];
        if top_entry.phase != BrowserImportPreviewEntryPhase::Pending {
            return None;
        }

        top_entry.phase = BrowserImportPreviewEntryPhase::Preparing;
        top_entry.error_text = None;
        self.inflight_prepare_preview_id = Some(top_entry.preview_id);
        Some(BrowserImportPreviewPrepareTask {
            preview_id: top_entry.preview_id,
            server_url: top_entry.server_url.clone(),
            claim_code: top_entry.claim_code.clone(),
        })
    }

    fn top_visible_index(&self) -> Option<usize> {
        self.entries.iter().rposition(|entry| entry.visible)
    }

    fn find_hidden_index_to_reveal(&self) -> Option<usize> {
        let top_activation_sequence = self
            .top_visible_index()
            .map(|index| self.entries[index].activation_sequence);

        self.entries.iter().position(|entry| {
            if entry.visible {
                return false;
            }

            match top_activation_sequence {
                Some(sequence) => entry.activation_sequence > sequence,
                None => true,
            }
        })
    }

    fn validate_top_visible_index(&self, preview_id: u64) -> Result<usize, TopValidationError> {
        let Some(top_index) = self.top_visible_index() else {
            return Err(TopValidationError::EmptyStack);
        };
        let top_preview_id = self.entries[top_index].preview_id;
        if top_preview_id == preview_id {
            return Ok(top_index);
        }

        if self
            .entries
            .iter()
            .any(|entry| entry.preview_id == preview_id)
        {
            return Err(TopValidationError::PreviewNotTop {
                preview_id,
                top_preview_id,
            });
        }

        Err(TopValidationError::PreviewNotFound { preview_id })
    }

    fn entry_mut(&mut self, preview_id: u64) -> Option<&mut BrowserImportPreviewEntry> {
        self.entries
            .iter_mut()
            .find(|entry| entry.preview_id == preview_id)
    }
}

impl BrowserImportPreviewEntry {
    fn snapshot_item(&self) -> BrowserImportPreviewStackItem {
        let (prepare_phase, capacity_bytes, read_only) = match self.phase {
            BrowserImportPreviewEntryPhase::Pending | BrowserImportPreviewEntryPhase::Preparing => {
                (BrowserImportPreviewPreparePhase::Preparing, None, None)
            }
            BrowserImportPreviewEntryPhase::Ready => {
                let prepared = self
                    .prepared
                    .as_ref()
                    .expect("prepared preview should contain a session");
                (
                    BrowserImportPreviewPreparePhase::Ready,
                    Some(prepared.metadata.disk_size_bytes),
                    Some(prepared.metadata.read_only),
                )
            }
            BrowserImportPreviewEntryPhase::Failed => {
                (BrowserImportPreviewPreparePhase::Failed, None, None)
            }
        };

        BrowserImportPreviewStackItem {
            preview_id: self.preview_id,
            display_name: self.display_name.clone(),
            server_url: self.server_url.clone(),
            claim_code: self.claim_code.clone(),
            received_at_ms: self.received_at_ms,
            prepare_phase,
            capacity_bytes,
            read_only,
            error_text: self.error_text.clone(),
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
enum TopValidationError {
    EmptyStack,
    PreviewNotFound {
        preview_id: u64,
    },
    PreviewNotTop {
        preview_id: u64,
        top_preview_id: u64,
    },
}

fn map_top_validation_to_dismiss_error(
    error: TopValidationError,
) -> DismissBrowserImportPreviewError {
    match error {
        TopValidationError::EmptyStack => DismissBrowserImportPreviewError::EmptyStack,
        TopValidationError::PreviewNotFound { preview_id } => {
            DismissBrowserImportPreviewError::PreviewNotFound { preview_id }
        }
        TopValidationError::PreviewNotTop {
            preview_id,
            top_preview_id,
        } => DismissBrowserImportPreviewError::PreviewNotTop {
            preview_id,
            top_preview_id,
        },
    }
}

fn map_top_validation_to_confirm_error(
    error: TopValidationError,
) -> ConfirmBrowserImportPreviewError {
    match error {
        TopValidationError::EmptyStack => ConfirmBrowserImportPreviewError::EmptyStack,
        TopValidationError::PreviewNotFound { preview_id } => {
            ConfirmBrowserImportPreviewError::PreviewNotFound { preview_id }
        }
        TopValidationError::PreviewNotTop {
            preview_id,
            top_preview_id,
        } => ConfirmBrowserImportPreviewError::PreviewNotTop {
            preview_id,
            top_preview_id,
        },
    }
}

#[cfg(test)]
mod tests {
    use crate::network::test_support::open_test_session;
    use crate::network::test_support::start_default_gateway;
    use crate::state::network_client::NetworkClientState;
    use network_core::SessionMetadata;

    use super::BrowserImportPreviewCleanupPlan;
    use super::BrowserImportPreviewPreparePhase;
    use super::BrowserImportPreviewPrepareStoreResult;
    use super::BrowserImportPreviewResolvedItemData;
    use super::BrowserImportPreviewState;
    use super::DismissBrowserImportPreviewError;

    fn build_preview(label: &str) -> BrowserImportPreviewResolvedItemData {
        BrowserImportPreviewResolvedItemData {
            display_name: label.to_string(),
            server_url: format!("zydn://{label}.example:9000"),
            claim_code: format!("claim-{}", label),
            received_at_ms: 1,
        }
    }

    fn open_session() -> (network_core::test_support::MockGateway, NetworkClientState, crate::network::test_support::TestOpenedSession) {
        let gateway = start_default_gateway("ABCDEFGHIJKLMNOP", 4096, false);
        let mut network_client = NetworkClientState::default();
        let opened = open_test_session(&mut network_client, &gateway, false);
        (gateway, network_client, opened)
    }

    fn sample_metadata() -> SessionMetadata {
        SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id: [0; 16],
        }
    }

    #[test]
    fn dismiss_requires_current_top_preview() {
        let mut state = BrowserImportPreviewState::default();
        let seq_a = state.reserve_activation_sequence();
        let seq_b = state.reserve_activation_sequence();
        state.insert_resolved(seq_a, build_preview("a"));
        state.insert_resolved(seq_b, build_preview("b"));

        let first = state.sync_presentation();
        let top_id = first
            .next_prepare_task
            .expect("first preview should begin preparing")
            .preview_id;
        let bottom_id = top_id + 1;
        let error = state
            .dismiss_top(bottom_id)
            .expect_err("hidden preview should not be dismissible");
        assert_eq!(
            error,
            DismissBrowserImportPreviewError::PreviewNotTop {
                preview_id: bottom_id,
                top_preview_id: top_id,
            }
        );
    }

    #[test]
    fn prepare_success_keeps_next_hidden_until_top_closed() {
        let mut state = BrowserImportPreviewState::default();
        let seq_a = state.reserve_activation_sequence();
        let seq_b = state.reserve_activation_sequence();
        state.insert_resolved(seq_a, build_preview("a"));
        state.insert_resolved(seq_b, build_preview("b"));

        let first = state.sync_presentation();
        let first_task = first
            .next_prepare_task
            .expect("first preview should begin preparing");
        assert_eq!(first.snapshot.entries.len(), 1);
        assert_eq!(
            first.snapshot.entries[0].prepare_phase,
            BrowserImportPreviewPreparePhase::Preparing
        );

        let (_gateway, _network_client, opened) = open_session();
        let success = state.complete_prepare_success(
            first_task.preview_id,
            "remote-a".to_string(),
            opened.logical_session_id,
            opened.session,
            sample_metadata(),
            opened.compact,
        );

        assert_eq!(
            success.store_result,
            BrowserImportPreviewPrepareStoreResult::Stored
        );
        assert_eq!(success.update.snapshot.entries.len(), 1);
        assert_eq!(
            success.update.snapshot.entries[0].prepare_phase,
            BrowserImportPreviewPreparePhase::Ready
        );
        assert!(success.update.next_prepare_task.is_none());
    }

    #[test]
    fn dismissing_ready_preview_returns_its_logical_session_for_cleanup() {
        let mut state = BrowserImportPreviewState::default();
        let sequence = state.reserve_activation_sequence();
        state.insert_resolved(sequence, build_preview("a"));
        let task = state
            .sync_presentation()
            .next_prepare_task
            .expect("preview should begin preparing");
        let (_gateway, _network_client, opened) = open_session();
        let expected_logical_session_id = opened.logical_session_id;
        state.complete_prepare_success(
            task.preview_id,
            "remote-a".to_string(),
            opened.logical_session_id,
            opened.session,
            sample_metadata(),
            opened.compact,
        );

        let dismissed = state
            .dismiss_top(task.preview_id)
            .expect("ready preview should be dismissible");
        match dismissed.cleanup {
            BrowserImportPreviewCleanupPlan::Session {
                logical_session_id,
                session,
            } => {
                assert_eq!(logical_session_id, expected_logical_session_id);
                session.close().expect("prepared session should close");
            }
            BrowserImportPreviewCleanupPlan::None => {
                panic!("ready preview must return its prepared session")
            }
        }
    }

    #[test]
    fn dismissing_preparing_preview_unblocks_next_hidden_preview() {
        let mut state = BrowserImportPreviewState::default();
        let seq_a = state.reserve_activation_sequence();
        let seq_b = state.reserve_activation_sequence();
        state.insert_resolved(seq_a, build_preview("a"));
        state.insert_resolved(seq_b, build_preview("b"));

        let first = state.sync_presentation();
        let first_task = first
            .next_prepare_task
            .expect("first preview should begin preparing");

        let dismissed = state
            .dismiss_top(first_task.preview_id)
            .expect("top preview should be dismissible");
        let next_task = dismissed
            .update
            .next_prepare_task
            .expect("next hidden preview should begin preparing");

        assert_eq!(dismissed.update.snapshot.entries.len(), 1);
        assert_eq!(
            dismissed.update.snapshot.entries[0].display_name,
            "b".to_string()
        );
        assert_eq!(next_task.claim_code, "claim-b".to_string());
    }

    #[test]
    fn confirming_ready_preview_reveals_next_hidden_preview() {
        let mut state = BrowserImportPreviewState::default();
        let seq_a = state.reserve_activation_sequence();
        let seq_b = state.reserve_activation_sequence();
        state.insert_resolved(seq_a, build_preview("a"));
        state.insert_resolved(seq_b, build_preview("b"));

        let first = state.sync_presentation();
        let first_task = first
            .next_prepare_task
            .expect("first preview should begin preparing");
        let (_gateway, _network_client, opened) = open_session();
        let success = state.complete_prepare_success(
            first_task.preview_id,
            "remote-a".to_string(),
            opened.logical_session_id,
            opened.session,
            sample_metadata(),
            opened.compact,
        );
        assert!(success.update.next_prepare_task.is_none());

        let confirmed = state
            .finish_confirm_success(first_task.preview_id)
            .expect("ready preview should confirm successfully");
        let next_task = confirmed
            .next_prepare_task
            .expect("next hidden preview should begin preparing after confirm");

        assert_eq!(confirmed.snapshot.entries.len(), 1);
        assert_eq!(confirmed.snapshot.entries[0].display_name, "b".to_string());
        assert_eq!(
            confirmed.snapshot.entries[0].prepare_phase,
            BrowserImportPreviewPreparePhase::Preparing
        );
        assert_eq!(next_task.claim_code, "claim-b".to_string());
    }
}
