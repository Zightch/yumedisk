use std::collections::BTreeSet;
use std::collections::HashMap;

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

    pub fn find_key_by_session_id(
        &self,
        server_url: &str,
        session_id: u64,
    ) -> Option<NetworkDiskKey> {
        self.entries.iter().find_map(|(key, session)| {
            if key.server_url == server_url && session.session.session_id() == session_id {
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

    pub fn is_reconnecting_for_server(&self, server_url: &str) -> bool {
        self.entries.iter().any(|(key, opened)| {
            key.server_url == server_url
                && opened
                    .session
                    .runtime()
                    .is_some_and(|runtime| runtime.is_recovering())
        })
    }

    pub fn reconnecting_server_urls(&self) -> BTreeSet<String> {
        self.entries
            .iter()
            .filter_map(|(key, opened)| {
                opened
                    .session
                    .runtime()
                    .is_some_and(|runtime| runtime.is_recovering())
                    .then(|| key.server_url.clone())
            })
            .collect()
    }
}
