mod drafts;
mod opened_sessions;
mod pending_events;

use network_core::client::DiskSession;
use network_core::client::EndpointKey;
use network_core::client::EndpointPhase;
use network_core::client::LogicalSessionId;
use network_core::client::NetworkClientError;
use network_core::client::NetworkRuntime;
use network_core::client::SessionMetadata;
use network_core::client::SessionPhase;
use std::collections::BTreeMap;
use std::collections::BTreeSet;
use std::collections::HashSet;
use std::hash::Hash;
use std::sync::Arc;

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
}

#[derive(Debug)]
pub struct NetworkClientState {
    runtime: NetworkRuntime,
    opened_sessions: OpenedSessionTable,
    drafts: DraftStore,
    pending_signals: PendingNetworkSignals,
    pending_rescan_keys: HashSet<NetworkDiskKey>,
    next_logical_session_id: u64,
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
            pending_rescan_keys: HashSet::new(),
            next_logical_session_id: 1,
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
        if let Some(opened) = self.opened_sessions.get(&key)
            && self.logical_session_is_reconnecting(opened.logical_session_id)
        {
            return true;
        }
        if self.opened_sessions.get(&key).is_none() && self.pending_rescan_keys.contains(&key) {
            return true;
        }
        false
    }

    pub fn reserve_rescan_endpoint(&mut self, server_url: &str, keys: &[NetworkDiskKey]) -> bool {
        if self.shutdown_started || keys.is_empty() {
            return false;
        }
        if self
            .pending_rescan_keys
            .iter()
            .any(|key| key.server_url == server_url)
        {
            return false;
        }
        if self.opened_sessions.entries().any(|(key, opened)| {
            key.server_url == server_url
                && (opened.session.is_reconnecting()
                    || opened.session.try_ensure_usable().is_ok()
                    || (opened.session.runtime().is_some() && !opened.session.is_terminal()))
        }) {
            return false;
        }
        if !self.endpoint_is_offline(server_url) {
            return false;
        }

        self.pending_rescan_keys.extend(keys.iter().cloned());
        true
    }

    pub fn finish_rescan_key(&mut self, key: &NetworkDiskKey) {
        self.pending_rescan_keys.remove(key);
    }

    pub fn reconnecting_disk_keys(&self) -> BTreeSet<(String, String)> {
        let mut keys = self
            .opened_sessions
            .entries()
            .filter(|(_, opened)| self.logical_session_is_reconnecting(opened.logical_session_id))
            .map(|(key, _)| (key.server_url.clone(), key.remote_disk_id.clone()))
            .collect::<BTreeSet<_>>();
        keys.extend(
            self.pending_rescan_keys
                .iter()
                .map(|key| (key.server_url.clone(), key.remote_disk_id.clone())),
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
        self.pending_rescan_keys.clear();
        NetworkClientShutdown {
            runtime: self.runtime.clone(),
        }
    }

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

    fn endpoint_is_offline(&self, server_url: &str) -> bool {
        let Ok(server_url) = network_core::config::ServerUrl::parse(server_url) else {
            return true;
        };
        self.runtime
            .endpoint_snapshot(&EndpointKey::new(&server_url))
            .is_none_or(|endpoint| endpoint.phase == EndpointPhase::Offline)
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
    use network_core::client::LogicalSessionId;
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
    fn pending_rescan_endpoint_is_unique_and_drives_the_reconnecting_badge() {
        let mut network_client = NetworkClientState::default();
        let key = NetworkDiskKey::new("zydn://127.0.0.1:9103", "A1b2C3d4E5f6G7h8");

        assert!(
            network_client.reserve_rescan_endpoint(&key.server_url, std::slice::from_ref(&key))
        );
        assert!(
            !network_client.reserve_rescan_endpoint(&key.server_url, std::slice::from_ref(&key))
        );
        assert!(network_client.is_reconnecting_for_disk(&key.server_url, &key.remote_disk_id,));
        assert!(
            network_client
                .reconnecting_disk_keys()
                .contains(&(key.server_url.clone(), key.remote_disk_id.clone()))
        );

        network_client.finish_rescan_key(&key);
        assert!(!network_client.is_reconnecting_for_disk(&key.server_url, &key.remote_disk_id,));
        assert!(network_client.reconnecting_disk_keys().is_empty());
    }

    #[test]
    fn rescan_skips_an_online_endpoint() {
        let mut network_client = NetworkClientState::default();
        let key = NetworkDiskKey::new("zydn://127.0.0.1:9104", "A1b2C3d4E5f6G7h8");
        let server_url = network_core::config::ServerUrl::parse(&key.server_url)
            .expect("server url should parse");
        network_client.runtime().mark_online(
            &network_core::client::EndpointKey::new(&server_url),
            network_core::client::ConnectionGeneration::new(1),
        );

        assert!(
            !network_client.reserve_rescan_endpoint(&key.server_url, std::slice::from_ref(&key))
        );
        assert!(network_client.reconnecting_disk_keys().is_empty());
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
