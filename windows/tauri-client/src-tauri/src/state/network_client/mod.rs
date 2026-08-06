mod connection_pool;
mod drafts;
mod opened_sessions;
mod pending_events;

use std::collections::BTreeMap;
use std::hash::Hash;
use std::sync::Arc;

use network_core::client::DiskSession;
use network_core::client::GatewayConnection;
use network_core::client::NetworkClientError;
use network_core::client::SessionMetadata;
use network_core::config::ServerUrl;

pub(crate) use self::connection_pool::ConnectionAcquireAction;
use self::connection_pool::ConnectionPool;
use self::drafts::DraftStore;
use self::opened_sessions::OpenedSessionTable;
use self::pending_events::PendingNetworkSignals;

#[derive(Debug, Clone, PartialEq, Eq, Hash)]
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
    SessionClosed { server_url: String, session_id: u64 },
    SessionDataChanged { server_url: String, session_id: u64 },
    ConnectionLost { server_url: String },
}

#[derive(Debug, Clone)]
pub struct OpenedNetworkDiskSession {
    pub key: NetworkDiskKey,
    pub session: DiskSession,
    pub metadata: SessionMetadata,
}

#[derive(Debug, Clone)]
pub struct NetworkDraftItem {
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
    pub connection: Arc<GatewayConnection>,
    pub items: BTreeMap<String, NetworkDraftItem>,
}

#[derive(Debug, Default)]
pub struct NetworkClientState {
    connection_pool: ConnectionPool,
    opened_sessions: OpenedSessionTable,
    drafts: DraftStore,
    pending_signals: PendingNetworkSignals,
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub(crate) struct NetworkClientDiagnosticSnapshot {
    pub connection_count: usize,
    pub connected_connection_count: usize,
    pub terminal_session_count: usize,
    pub pending_cleanup_count: usize,
    pub pending_data_changed_count: usize,
}

impl NetworkClientState {
    pub fn begin_acquire_connection(
        &mut self,
        server_url: &ServerUrl,
    ) -> Result<ConnectionAcquireAction, NetworkClientError> {
        self.connection_pool
            .begin_acquire_connection(server_url, &self.pending_signals)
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

    pub fn find_opened_session_by_session_id(
        &self,
        server_url: &str,
        session_id: u64,
    ) -> Option<NetworkDiskKey> {
        self.opened_sessions
            .find_key_by_session_id(server_url, session_id)
    }

    pub fn opened_session_keys_for_server(&self, server_url: &str) -> Vec<NetworkDiskKey> {
        self.opened_sessions.keys_for_server(server_url)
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

    pub fn release_connection_after_session_close(&mut self, server_url: &str) {
        self.connection_pool
            .release_connection_after_session_close(server_url);
    }

    pub fn cleanup_connection_if_idle(&mut self, server_url: &str) {
        self.connection_pool.cleanup_connection_if_idle(server_url);
    }

    pub(crate) fn try_diagnostic_snapshot(&self) -> Option<NetworkClientDiagnosticSnapshot> {
        let (connection_count, connected_connection_count) =
            self.connection_pool.try_diagnostic_counts()?;
        let sessions = self.opened_sessions.diagnostic_sessions();
        let (pending_cleanup_count, pending_data_changed_count) =
            self.pending_signals.try_diagnostic_counts()?;
        let terminal_session_count = sessions
            .iter()
            .filter(|session| session.try_diagnostic_snapshot().terminal)
            .count();

        Some(NetworkClientDiagnosticSnapshot {
            connection_count,
            connected_connection_count,
            terminal_session_count,
            pending_cleanup_count,
            pending_data_changed_count,
        })
    }

    #[cfg(test)]
    pub(crate) fn push_test_event(&self, event: NetworkClientEvent) {
        self.pending_signals.push_event(event);
    }
}

impl NetworkCreateDraft {
    pub fn new(draft_id: String, server_url: String, connection: Arc<GatewayConnection>) -> Self {
        Self {
            draft_id,
            server_url,
            connection,
            items: BTreeMap::new(),
        }
    }

    pub fn insert_item(&mut self, item: NetworkDraftItem) {
        self.items.insert(item.key.remote_disk_id.clone(), item);
    }

    pub fn remove_item(&mut self, remote_disk_id: &str) -> Option<NetworkDraftItem> {
        self.items.remove(remote_disk_id)
    }
}

#[cfg(test)]
mod tests {
    use super::NetworkClientState;

    #[test]
    fn media_invalidations_drain_once_and_deduplicate() {
        let network_client = NetworkClientState::default();

        let invalidate_disk_two = network_client.media_invalidation_handler("disk-2");
        let invalidate_disk_one = network_client.media_invalidation_handler("disk-1");

        invalidate_disk_two();
        invalidate_disk_one();
        invalidate_disk_two();

        let diagnostic = network_client
            .try_diagnostic_snapshot()
            .expect("uncontended network state should be observable");
        assert_eq!(diagnostic.pending_cleanup_count, 3);
        assert_eq!(diagnostic.pending_data_changed_count, 0);

        assert_eq!(
            network_client.drain_media_invalidations(),
            vec!["disk-1".to_string(), "disk-2".to_string()]
        );
        assert!(network_client.drain_media_invalidations().is_empty());
    }
}
