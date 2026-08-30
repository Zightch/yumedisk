mod connection_pool;
mod drafts;
mod opened_sessions;
mod pending_events;

use std::collections::BTreeMap;
use std::collections::BTreeSet;
use std::hash::Hash;
use std::sync::Arc;

use network_core::client::DiskSession;
use network_core::client::GatewayConnection;
use network_core::client::GatewayRuntime;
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
    SessionClosed {
        server_url: String,
        session_id: u64,
        reason_code: u16,
    },
    SessionTerminal {
        server_url: String,
        session_id: u64,
        error: NetworkClientError,
    },
    SessionDataChanged {
        server_url: String,
        session_id: u64,
    },
    ConnectionLost {
        server_url: String,
    },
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

#[derive(Debug)]
pub(crate) struct NetworkClientShutdown {
    sessions: Vec<DiskSession>,
    draft_connections: Vec<Arc<GatewayConnection>>,
    connections: Vec<(GatewayRuntime, Arc<GatewayConnection>)>,
}

impl NetworkClientShutdown {
    pub(crate) fn execute(self) {
        for session in self.sessions {
            let _ = session.close();
        }
        for connection in self.draft_connections {
            let _ = connection.close();
        }
        for (runtime, connection) in self.connections {
            runtime.close();
            let _ = connection.close();
        }
    }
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

    pub fn is_reconnecting_for_disk(&self, server_url: &str, remote_disk_id: &str) -> bool {
        self.opened_sessions
            .is_reconnecting_for_disk(server_url, remote_disk_id)
    }

    pub fn reconnecting_disk_keys(&self) -> BTreeSet<(String, String)> {
        self.opened_sessions.reconnecting_disk_keys()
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

    pub fn draft_session_by_session_id(
        &self,
        server_url: &str,
        session_id: u64,
    ) -> Option<DiskSession> {
        for draft_id in self.drafts.ids_for_server(server_url) {
            let Some(draft) = self.drafts.get(&draft_id) else {
                continue;
            };
            if let Some(item) = draft
                .items
                .values()
                .find(|item| item.session.session_id() == session_id)
            {
                return Some(item.session.clone());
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

    pub fn release_connection_after_session_close(&mut self, server_url: &str) {
        self.connection_pool
            .release_connection_after_session_close(server_url);
    }

    pub fn cleanup_connection_if_idle(&mut self, server_url: &str) {
        self.connection_pool.cleanup_connection_if_idle(server_url);
    }

    pub(crate) fn shutdown(&mut self) -> NetworkClientShutdown {
        let opened_sessions = std::mem::take(&mut self.opened_sessions);
        let drafts = std::mem::take(&mut self.drafts);
        let mut sessions = Vec::new();
        let mut draft_connections = Vec::new();

        for opened_session in opened_sessions.drain() {
            sessions.push(opened_session.session);
        }
        for draft in drafts.drain() {
            for item in draft.items.into_values() {
                sessions.push(item.session);
            }
            draft_connections.push(draft.connection);
        }
        let connections = self.connection_pool.shutdown();
        NetworkClientShutdown {
            sessions,
            draft_connections,
            connections,
        }
    }

    pub fn runtime_for_connection(
        &self,
        server_url: &str,
        connection: &Arc<GatewayConnection>,
    ) -> Option<GatewayRuntime> {
        self.connection_pool
            .runtime_for_connection(server_url, connection)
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
    use std::sync::Arc;

    use network_core::client::DiskSession;
    use network_core::client::SessionMetadata;
    use network_core::test_support::stage_connection;

    use super::NetworkClientState;
    use super::NetworkCreateDraft;
    use super::NetworkDiskKey;
    use super::NetworkDraftItem;
    use super::OpenedNetworkDiskSession;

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

        let mut draft = NetworkCreateDraft::new(
            "draft-1".to_string(),
            "zydn://127.0.0.1:9102".to_string(),
            draft_connection,
        );
        draft.insert_item(NetworkDraftItem {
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
