use std::sync::Arc;
use std::sync::Mutex;

use network_core::client::NetworkClientError;
use network_core::client::SessionCloseNotice;
use network_core::client::SessionDataChangedNotice;

use super::NetworkClientEvent;

#[derive(Debug, Default)]
pub struct PendingNetworkSignals {
    pending_events: Arc<Mutex<Vec<NetworkClientEvent>>>,
    pending_media_invalidations: Arc<Mutex<Vec<String>>>,
}

impl PendingNetworkSignals {
    pub fn session_notice_handler(
        &self,
        server_url: &str,
    ) -> Arc<dyn Fn(SessionCloseNotice) + Send + Sync> {
        let pending_events = Arc::clone(&self.pending_events);
        let notice_server_url = server_url.to_string();
        Arc::new(move |notice| {
            if let Ok(mut events) = pending_events.lock() {
                events.push(NetworkClientEvent::SessionClosed {
                    server_url: notice_server_url.clone(),
                    session_id: notice.session_id,
                    reason_code: notice.reason_code,
                });
            }
        })
    }

    pub fn session_terminal_handler(
        &self,
        server_url: &str,
    ) -> Arc<dyn Fn(u64, NetworkClientError) + Send + Sync> {
        let pending_events = Arc::clone(&self.pending_events);
        let terminal_server_url = server_url.to_string();
        Arc::new(move |session_id, error| {
            if let Ok(mut events) = pending_events.lock() {
                events.push(NetworkClientEvent::SessionTerminal {
                    server_url: terminal_server_url.clone(),
                    session_id,
                    error,
                });
            }
        })
    }

    pub fn disconnect_handler(&self, server_url: &str) -> Arc<dyn Fn() + Send + Sync> {
        let pending_events = Arc::clone(&self.pending_events);
        let disconnect_server_url = server_url.to_string();
        Arc::new(move || {
            if let Ok(mut events) = pending_events.lock() {
                events.push(NetworkClientEvent::ConnectionLost {
                    server_url: disconnect_server_url.clone(),
                });
            }
        })
    }

    pub fn session_data_changed_handler(
        &self,
        server_url: &str,
    ) -> Arc<dyn Fn(SessionDataChangedNotice) + Send + Sync> {
        let pending_events = Arc::clone(&self.pending_events);
        let notice_server_url = server_url.to_string();
        Arc::new(move |notice| {
            if let Ok(mut events) = pending_events.lock() {
                events.push(NetworkClientEvent::SessionDataChanged {
                    server_url: notice_server_url.clone(),
                    session_id: notice.session_id,
                });
            }
        })
    }

    pub fn drain_events(&self) -> Vec<NetworkClientEvent> {
        let mut events = self
            .pending_events
            .lock()
            .expect("network pending events poisoned");
        events.drain(..).collect()
    }

    pub fn media_invalidation_handler(
        &self,
        local_disk_id: impl Into<String>,
    ) -> Arc<dyn Fn() + Send + Sync> {
        let pending_media_invalidations = Arc::clone(&self.pending_media_invalidations);
        let local_disk_id = local_disk_id.into();

        Arc::new(move || {
            if let Ok(mut invalidations) = pending_media_invalidations.lock() {
                invalidations.push(local_disk_id.clone());
            }
        })
    }

    pub fn drain_media_invalidations(&self) -> Vec<String> {
        let mut invalidations = self
            .pending_media_invalidations
            .lock()
            .expect("network media invalidations poisoned")
            .drain(..)
            .collect::<Vec<_>>();
        invalidations.sort();
        invalidations.dedup();
        invalidations
    }

    #[cfg(test)]
    pub fn push_event(&self, event: NetworkClientEvent) {
        self.pending_events
            .lock()
            .expect("network pending events poisoned")
            .push(event);
    }
}
