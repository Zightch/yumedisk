use std::sync::Arc;
use std::sync::Mutex;

use network_core::NetworkRuntimeEvent;

use super::NetworkClientEvent;

#[derive(Debug, Default)]
pub struct PendingNetworkSignals {
    pending_events: Arc<Mutex<Vec<NetworkClientEvent>>>,
    pending_media_invalidations: Arc<Mutex<Vec<String>>>,
}

impl PendingNetworkSignals {
    pub fn runtime_event_handler(&self) -> impl Fn(NetworkRuntimeEvent) + Send + Sync + 'static {
        let pending_events = Arc::clone(&self.pending_events);
        move |event| {
            let mapped = match event {
                NetworkRuntimeEvent::SessionTerminal {
                    logical_session_id,
                    error,
                } => NetworkClientEvent::SessionTerminal {
                    logical_session_id,
                    error,
                },
                NetworkRuntimeEvent::SessionDataChanged { logical_session_id } => {
                    NetworkClientEvent::SessionDataChanged { logical_session_id }
                }
                NetworkRuntimeEvent::RemoteSessionClosed { .. }
                | NetworkRuntimeEvent::ConnectionDisconnected { .. } => return,
            };
            if let Ok(mut events) = pending_events.lock() {
                events.push(mapped);
            }
        }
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
