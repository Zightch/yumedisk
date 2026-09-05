mod drafts;
mod opened_sessions;
mod pending_events;

use network_core::client::DiskSession;
use network_core::client::LogicalSessionId;
use network_core::client::NetworkClientError;
use network_core::client::NetworkRuntime;
use network_core::client::SessionMetadata;
use network_core::client::SessionPhase;
use std::collections::BTreeMap;
use std::collections::BTreeSet;
use std::hash::Hash;
use std::sync::Arc;

use self::drafts::DraftStore;
use self::opened_sessions::OpenedSessionTable;
use self::pending_events::PendingNetworkSignals;

#[derive(Debug, Clone, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct NetworkDiskKey {
    pub server_url: String,
    pub remote_disk_id: String,
}

impl NetworkDiskKey {
    pub fn new(server_url: impl Into<String>, remote_disk_id: impl Into<String>) -> Self {
        Self {
            server_url: server_url.into(),
            remote_disk_id: remote_disk_id.into(),
        }
    }
}

#[derive(Debug, Clone)]
pub enum NetworkClientEvent {
    SessionTerminal {
        logical_session_id: LogicalSessionId,
        error: NetworkClientError,
    },
    SessionDataChanged {
        logical_session_id: LogicalSessionId,
    },
}

#[derive(Debug, Clone)]
pub struct OpenedNetworkDiskSession {
    pub logical_session_id: LogicalSessionId,
    pub key: NetworkDiskKey,
    pub session: DiskSession,
    pub metadata: SessionMetadata,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct NetworkRecoveryRequest {
    pub key: NetworkDiskKey,
    pub revision: u64,
}

#[derive(Debug, Clone)]
pub struct NetworkDraftItem {
    pub logical_session_id: LogicalSessionId,
    pub key: NetworkDiskKey,
    pub disk_name: String,
    pub auth_material: String,
    pub session: DiskSession,
    pub metadata: SessionMetadata,
}

#[derive(Debug, Clone)]
pub struct NetworkCreateDraft {
    pub draft_id: String,
    pub server_url: String,
    pub items: BTreeMap<String, NetworkDraftItem>,
    revision: u64,
    submitting_revision: Option<u64>,
}

#[derive(Debug)]
pub struct NetworkClientState {
    runtime: NetworkRuntime,
    opened_sessions: OpenedSessionTable,
    drafts: DraftStore,
    pending_signals: PendingNetworkSignals,
    pending_recoveries: BTreeMap<NetworkDiskKey, u64>,
    next_logical_session_id: u64,
    next_recovery_revision: u64,
    shutdown_started: bool,
}

#[derive(Debug)]
pub(crate) struct NetworkClientShutdown {
    runtime: NetworkRuntime,
}

impl NetworkClientShutdown {
    pub(crate) fn execute(self) {
        self.runtime.close_all();
    }
}

impl Default for NetworkClientState {
    fn default() -> Self {
        let pending_signals = PendingNetworkSignals::default();
        let runtime = NetworkRuntime::new();
        runtime.set_event_handler(Some(pending_signals.runtime_event_handler()));
        Self {
            runtime,
            opened_sessions: OpenedSessionTable::default(),
            drafts: DraftStore::default(),
            pending_signals,
            pending_recoveries: BTreeMap::new(),
            next_logical_session_id: 1,
            next_recovery_revision: 1,
            shutdown_started: false,
        }
    }
}

impl NetworkClientState {
    pub fn runtime(&self) -> NetworkRuntime {
        self.runtime.clone()
    }

    pub fn allocate_logical_session_id(&mut self) -> LogicalSessionId {
        let id = LogicalSessionId::new(self.next_logical_session_id);
        self.next_logical_session_id = self.next_logical_session_id.saturating_add(1).max(1);
        id
    }

    pub fn insert_opened_session(&mut self, session: OpenedNetworkDiskSession) {
        self.opened_sessions.insert(session);
    }

    pub fn opened_session(&self, key: &NetworkDiskKey) -> Option<OpenedNetworkDiskSession> {
        self.opened_sessions.get(key)
    }

    pub fn remove_opened_session(
        &mut self,
        key: &NetworkDiskKey,
    ) -> Option<OpenedNetworkDiskSession> {
        self.opened_sessions.remove(key)
    }

    pub fn remove_opened_session_if_logical_id(
        &mut self,
        key: &NetworkDiskKey,
        logical_session_id: LogicalSessionId,
    ) -> Option<OpenedNetworkDiskSession> {
        self.opened_sessions
            .remove_if_logical_id(key, logical_session_id)
    }

    pub fn find_opened_session_by_logical_session_id(
        &self,
        logical_session_id: LogicalSessionId,
    ) -> Option<NetworkDiskKey> {
        self.opened_sessions
            .find_key_by_logical_session_id(logical_session_id)
    }

    pub fn opened_session_keys_for_server(&self, server_url: &str) -> Vec<NetworkDiskKey> {
        self.opened_sessions.keys_for_server(server_url)
    }

    pub fn is_reconnecting_for_disk(&self, server_url: &str, remote_disk_id: &str) -> bool {
        let key = NetworkDiskKey::new(server_url, remote_disk_id);
        self.pending_recoveries.contains_key(&key)
            || self.opened_sessions.get(&key).is_some_and(|opened| {
                self.logical_session_is_reconnecting(opened.logical_session_id)
            })
    }

    pub fn request_recovery(&mut self, keys: impl IntoIterator<Item = NetworkDiskKey>) -> usize {
        if self.shutdown_started {
            return 0;
        }

        let mut inserted = 0;
        for key in keys {
            if self.pending_recoveries.contains_key(&key) {
                continue;
            }
            let revision = self.next_recovery_revision;
            self.next_recovery_revision = self.next_recovery_revision.saturating_add(1).max(1);
            self.pending_recoveries.insert(key, revision);
            inserted += 1;
        }
        inserted
    }

    pub fn pending_recoveries(&self) -> Vec<NetworkRecoveryRequest> {
        self.pending_recoveries
            .iter()
            .map(|(key, revision)| NetworkRecoveryRequest {
                key: key.clone(),
                revision: *revision,
            })
            .collect()
    }

    pub fn finish_recovery(&mut self, request: &NetworkRecoveryRequest) -> bool {
        let is_current = self
            .pending_recoveries
            .get(&request.key)
            .is_some_and(|revision| *revision == request.revision);
        is_current && self.pending_recoveries.remove(&request.key).is_some()
    }

    pub fn cancel_recovery(&mut self, key: &NetworkDiskKey) -> bool {
        self.pending_recoveries.remove(key).is_some()
    }

    pub fn insert_recovered_session_if_requested(
        &mut self,
        request: &NetworkRecoveryRequest,
        session: OpenedNetworkDiskSession,
    ) -> bool {
        if self.shutdown_started
            || self
                .pending_recoveries
                .get(&request.key)
                .is_none_or(|revision| *revision != request.revision)
            || self.opened_sessions.get(&request.key).is_some()
        {
            return false;
        }
        self.opened_sessions.insert(session);
        true
    }

    pub fn reconnecting_disk_keys(&self) -> BTreeSet<(String, String)> {
        let mut keys = self
            .opened_sessions
            .entries()
            .filter(|(_, opened)| self.logical_session_is_reconnecting(opened.logical_session_id))
            .map(|(key, _)| (key.server_url.clone(), key.remote_disk_id.clone()))
            .collect::<BTreeSet<_>>();
        keys.extend(
            self.pending_recoveries
                .iter()
                .map(|(key, _)| (key.server_url.clone(), key.remote_disk_id.clone())),
        );
        keys
    }

    pub fn insert_draft(&mut self, draft: NetworkCreateDraft) {
        self.drafts.insert(draft);
    }

    pub fn draft(&self, draft_id: &str) -> Option<&NetworkCreateDraft> {
        self.drafts.get(draft_id)
    }

    pub fn draft_mut(&mut self, draft_id: &str) -> Option<&mut NetworkCreateDraft> {
        self.drafts.get_mut(draft_id)
    }

    pub fn draft_ids_for_server(&self, server_url: &str) -> Vec<String> {
        self.drafts.ids_for_server(server_url)
    }

    pub fn draft_session_by_logical_session_id(
        &self,
        logical_session_id: LogicalSessionId,
    ) -> Option<(String, String)> {
        for draft_id in self.drafts.all_ids() {
            let Some(draft) = self.drafts.get(&draft_id) else {
                continue;
            };
            if let Some(item) = draft
                .items
                .values()
                .find(|item| item.logical_session_id == logical_session_id)
            {
                return Some((draft_id, item.key.remote_disk_id.clone()));
            }
        }
        None
    }

    pub fn remove_draft(&mut self, draft_id: &str) -> Option<NetworkCreateDraft> {
        self.drafts.remove(draft_id)
    }

    pub fn allocate_draft_id(&mut self) -> String {
        self.drafts.allocate_id()
    }

    pub fn drain_events(&self) -> Vec<NetworkClientEvent> {
        self.pending_signals.drain_events()
    }

    pub fn media_invalidation_handler(
        &self,
        local_disk_id: impl Into<String>,
    ) -> Arc<dyn Fn() + Send + Sync> {
        self.pending_signals
            .media_invalidation_handler(local_disk_id)
    }

    pub fn drain_media_invalidations(&self) -> Vec<String> {
        self.pending_signals.drain_media_invalidations()
    }

    pub(crate) fn shutdown(&mut self) -> NetworkClientShutdown {
        self.shutdown_started = true;
        self.opened_sessions = OpenedSessionTable::default();
        self.drafts = DraftStore::default();
        self.pending_recoveries.clear();
        NetworkClientShutdown {
            runtime: self.runtime.clone(),
        }
    }

    #[cfg(test)]
    pub(crate) fn shutdown_started(&self) -> bool {
        self.shutdown_started
    }

    fn logical_session_is_reconnecting(&self, logical_session_id: LogicalSessionId) -> bool {
        self.runtime
            .session_snapshot(logical_session_id)
            .is_some_and(|session| {
                matches!(
                    session.phase,
                    SessionPhase::WaitingConnection
                        | SessionPhase::Authenticating(_)
                        | SessionPhase::Opening(_)
                        | SessionPhase::Describing(_)
                        | SessionPhase::RetryWaiting
                )
            })
    }

    #[cfg(test)]
    pub(crate) fn push_test_event(&self, event: NetworkClientEvent) {
        self.pending_signals.push_event(event);
    }
}

impl NetworkCreateDraft {
    pub fn new(draft_id: String, server_url: String) -> Self {
        Self {
            draft_id,
            server_url,
            items: BTreeMap::new(),
            revision: 1,
            submitting_revision: None,
        }
    }

    pub fn insert_item(&mut self, item: NetworkDraftItem) {
        self.items.insert(item.key.remote_disk_id.clone(), item);
        self.revision = self.revision.saturating_add(1).max(1);
    }

    pub fn remove_item(&mut self, remote_disk_id: &str) -> Option<NetworkDraftItem> {
        let removed = self.items.remove(remote_disk_id);
        if removed.is_some() {
            self.revision = self.revision.saturating_add(1).max(1);
        }
        removed
    }

    pub fn revision(&self) -> u64 {
        self.revision
    }

    pub fn is_submitting(&self) -> bool {
        self.submitting_revision.is_some()
    }

    pub fn begin_submission(&mut self, expected_revision: u64) -> bool {
        if self.revision != expected_revision || self.submitting_revision.is_some() {
            return false;
        }
        self.submitting_revision = Some(expected_revision);
        true
    }

    pub fn submission_is_current(&self, expected_revision: u64) -> bool {
        self.revision == expected_revision && self.submitting_revision == Some(expected_revision)
    }

    pub fn cancel_submission(&mut self, expected_revision: u64) {
        if self.submitting_revision == Some(expected_revision) {
            self.submitting_revision = None;
        }
    }
}

#[cfg(test)]
mod tests {
    use std::sync::Arc;

    use network_core::client::DiskSession;
    use network_core::client::LogicalSessionId;
    use network_core::client::SessionMetadata;
    use network_core::test_support::stage_connection;

    use super::NetworkClientState;
    use super::NetworkCreateDraft;
    use super::NetworkDiskKey;
    use super::NetworkDraftItem;
    use super::OpenedNetworkDiskSession;

    fn opened_session(key: NetworkDiskKey, logical_session_id: u64) -> OpenedNetworkDiskSession {
        let connection = stage_connection(&key.server_url, logical_session_id);
        let session = DiskSession::new(
            Arc::clone(&connection),
            logical_session_id,
            network_core::config::NetworkRuntimeConfigHandle::default(),
        )
        .expect("opened session should build");
        OpenedNetworkDiskSession {
            logical_session_id: LogicalSessionId::new(logical_session_id),
            key,
            session,
            metadata: SessionMetadata {
                disk_size_bytes: 4096,
                read_only: false,
                backend_id: [0; 16],
            },
        }
    }

    #[test]
    fn media_invalidations_drain_once_and_deduplicate() {
        let network_client = NetworkClientState::default();

        let invalidate_disk_two = network_client.media_invalidation_handler("disk-2");
        let invalidate_disk_one = network_client.media_invalidation_handler("disk-1");

        invalidate_disk_two();
        invalidate_disk_one();
        invalidate_disk_two();

        assert_eq!(
            network_client.drain_media_invalidations(),
            vec!["disk-1".to_string(), "disk-2".to_string()]
        );
        assert!(network_client.drain_media_invalidations().is_empty());
    }

    #[test]
    fn pending_recovery_is_idempotent_and_drives_the_connecting_badge() {
        let mut network_client = NetworkClientState::default();
        let key = NetworkDiskKey::new("zydn://127.0.0.1:9103", "A1b2C3d4E5f6G7h8");

        assert_eq!(network_client.request_recovery([key.clone()]), 1);
        assert_eq!(network_client.request_recovery([key.clone()]), 0);
        assert!(network_client.is_reconnecting_for_disk(&key.server_url, &key.remote_disk_id,));
        assert!(
            network_client
                .reconnecting_disk_keys()
                .contains(&(key.server_url.clone(), key.remote_disk_id.clone()))
        );

        let request = network_client
            .pending_recoveries()
            .into_iter()
            .next()
            .expect("recovery should be pending");
        assert!(network_client.finish_recovery(&request));
        assert!(!network_client.is_reconnecting_for_disk(&key.server_url, &key.remote_disk_id,));
        assert!(network_client.reconnecting_disk_keys().is_empty());
    }

    #[test]
    fn pending_recovery_drives_the_connecting_badge_alongside_a_terminal_session() {
        let mut network_client = NetworkClientState::default();
        let key = NetworkDiskKey::new("zydn://127.0.0.1:9108", "A1b2C3d4E5f6G7h8");
        let session = opened_session(key.clone(), 82);
        session.session.close().expect("session should close");
        network_client.insert_opened_session(session);

        assert_eq!(network_client.request_recovery([key.clone()]), 1);
        assert!(network_client.is_reconnecting_for_disk(&key.server_url, &key.remote_disk_id));
    }

    #[test]
    fn draft_submission_revision_is_exclusive_and_cancelable() {
        let mut draft =
            NetworkCreateDraft::new("draft-1".to_string(), "zydn://127.0.0.1:9109".to_string());
        let revision = draft.revision();

        assert!(draft.begin_submission(revision));
        assert!(draft.is_submitting());
        assert!(!draft.begin_submission(revision));

        draft.cancel_submission(revision);
        assert!(!draft.is_submitting());
    }

    #[test]
    fn recovery_request_deduplicates_keys() {
        let mut network_client = NetworkClientState::default();
        let key = NetworkDiskKey::new("zydn://127.0.0.1:9104", "A1b2C3d4E5f6G7h8");
        assert_eq!(
            network_client.request_recovery([key.clone(), key.clone()]),
            1
        );
        assert_eq!(
            network_client
                .pending_recoveries()
                .into_iter()
                .map(|request| request.key)
                .collect::<Vec<_>>(),
            vec![key]
        );
    }

    #[test]
    fn stale_recovery_revision_cannot_finish_a_new_request() {
        let mut network_client = NetworkClientState::default();
        let key = NetworkDiskKey::new("zydn://127.0.0.1:9106", "A1b2C3d4E5f6G7h8");
        assert_eq!(network_client.request_recovery([key.clone()]), 1);
        let stale = network_client.pending_recoveries()[0].clone();
        assert!(network_client.cancel_recovery(&key));
        assert_eq!(network_client.request_recovery([key.clone()]), 1);

        assert!(!network_client.finish_recovery(&stale));
        let current = network_client.pending_recoveries();
        assert_eq!(current.len(), 1);
        assert_eq!(current[0].key, key);
        assert_ne!(current[0].revision, stale.revision);
    }

    #[test]
    fn stale_recovery_revision_cannot_insert_a_session() {
        let mut network_client = NetworkClientState::default();
        let key = NetworkDiskKey::new("zydn://127.0.0.1:9107", "A1b2C3d4E5f6G7h8");
        assert_eq!(network_client.request_recovery([key.clone()]), 1);
        let stale = network_client.pending_recoveries()[0].clone();
        assert!(network_client.cancel_recovery(&key));
        assert_eq!(network_client.request_recovery([key.clone()]), 1);

        assert!(
            !network_client
                .insert_recovered_session_if_requested(&stale, opened_session(key.clone(), 81),)
        );
        assert!(network_client.opened_session(&key).is_none());
        assert_eq!(network_client.pending_recoveries().len(), 1);
    }

    #[test]
    fn shutdown_drops_pending_recovery_and_rejects_new_requests() {
        let mut network_client = NetworkClientState::default();
        let key = NetworkDiskKey::new("zydn://127.0.0.1:9105", "A1b2C3d4E5f6G7h8");
        assert_eq!(network_client.request_recovery([key]), 1);

        network_client.shutdown().execute();

        assert!(network_client.pending_recoveries().is_empty());
        assert_eq!(
            network_client.request_recovery([NetworkDiskKey::new(
                "zydn://127.0.0.1:9105",
                "A1b2C3d4E5f6G7h8",
            )]),
            0
        );
    }

    #[test]
    fn shutdown_closes_opened_and_draft_sessions() {
        let opened_connection = stage_connection("zydn://127.0.0.1:9101", 71);
        let opened_session = DiskSession::new(
            Arc::clone(&opened_connection),
            71,
            network_core::config::NetworkRuntimeConfigHandle::default(),
        )
        .expect("opened session should build");
        let opened_session_handle = opened_session.clone();

        let draft_connection = stage_connection("zydn://127.0.0.1:9102", 72);
        let draft_session = DiskSession::new(
            Arc::clone(&draft_connection),
            72,
            network_core::config::NetworkRuntimeConfigHandle::default(),
        )
        .expect("draft session should build");
        let draft_session_handle = draft_session.clone();

        let mut draft =
            NetworkCreateDraft::new("draft-1".to_string(), "zydn://127.0.0.1:9102".to_string());
        draft.insert_item(NetworkDraftItem {
            logical_session_id: LogicalSessionId::new(72),
            key: NetworkDiskKey::new("zydn://127.0.0.1:9102", "A1b2C3d4E5f6G7h8"),
            disk_name: "draft-disk".to_string(),
            auth_material: "claim".to_string(),
            session: draft_session,
            metadata: SessionMetadata {
                disk_size_bytes: 4096,
                read_only: false,
                backend_id: [0; 16],
            },
        });

        let mut network_client = NetworkClientState::default();
        network_client.insert_opened_session(OpenedNetworkDiskSession {
            logical_session_id: LogicalSessionId::new(71),
            key: NetworkDiskKey::new("zydn://127.0.0.1:9101", "Z9y8X7w6V5u4T3s2"),
            session: opened_session,
            metadata: SessionMetadata {
                disk_size_bytes: 4096,
                read_only: false,
                backend_id: [0; 16],
            },
        });
        network_client.insert_draft(draft);

        network_client.shutdown().execute();

        assert!(network_client.shutdown_started());
        assert!(opened_session_handle.ensure_usable().is_err());
        assert!(draft_session_handle.ensure_usable().is_err());
        assert!(
            network_client
                .opened_session_keys_for_server("zydn://127.0.0.1:9101")
                .is_empty()
        );
        assert!(network_client.draft("draft-1").is_none());
    }
}
