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

    pub fn drain(self) -> impl Iterator<Item = OpenedNetworkDiskSession> {
        self.entries.into_values()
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

    pub fn is_reconnecting_for_disk(&self, server_url: &str, remote_disk_id: &str) -> bool {
        let key = NetworkDiskKey::new(server_url, remote_disk_id);
        self.entries
            .get(&key)
            .is_some_and(|opened| opened.session.is_reconnecting())
    }

    pub fn reconnecting_disk_keys(&self) -> BTreeSet<(String, String)> {
        self.entries
            .iter()
            .filter_map(|(key, opened)| {
                opened
                    .session
                    .is_reconnecting()
                    .then(|| (key.server_url.clone(), key.remote_disk_id.clone()))
            })
            .collect()
    }
}
