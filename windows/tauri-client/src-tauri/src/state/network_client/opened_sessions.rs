use std::collections::HashMap;

use network_core::client::LogicalSessionId;

use super::NetworkDiskKey;
use super::OpenedNetworkDiskSession;

#[derive(Debug, Default)]
pub struct OpenedSessionTable {
    entries: HashMap<NetworkDiskKey, OpenedNetworkDiskSession>,
}

impl OpenedSessionTable {
    pub fn insert(&mut self, session: OpenedNetworkDiskSession) {
        self.entries.insert(session.key.clone(), session);
    }

    pub fn get(&self, key: &NetworkDiskKey) -> Option<OpenedNetworkDiskSession> {
        self.entries.get(key).cloned()
    }

    pub fn remove(&mut self, key: &NetworkDiskKey) -> Option<OpenedNetworkDiskSession> {
        self.entries.remove(key)
    }

    pub fn remove_if_logical_id(
        &mut self,
        key: &NetworkDiskKey,
        logical_session_id: LogicalSessionId,
    ) -> Option<OpenedNetworkDiskSession> {
        let matches = self
            .entries
            .get(key)
            .is_some_and(|session| session.logical_session_id == logical_session_id);
        matches.then(|| self.entries.remove(key)).flatten()
    }

    pub fn find_key_by_logical_session_id(
        &self,
        logical_session_id: LogicalSessionId,
    ) -> Option<NetworkDiskKey> {
        self.entries.iter().find_map(|(key, session)| {
            if session.logical_session_id == logical_session_id {
                Some(key.clone())
            } else {
                None
            }
        })
    }

    pub fn keys_for_server(&self, server_url: &str) -> Vec<NetworkDiskKey> {
        self.entries
            .keys()
            .filter(|key| key.server_url == server_url)
            .cloned()
            .collect()
    }

    pub fn entries(&self) -> impl Iterator<Item = (&NetworkDiskKey, &OpenedNetworkDiskSession)> {
        self.entries.iter()
    }
}
