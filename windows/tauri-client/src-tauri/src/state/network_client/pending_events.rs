use std::sync::Arc;
use std::sync::Mutex;

use network_core::{LogicalSessionId, NetworkRuntimeEvent};

use super::NetworkClientEvent;

#[derive(Clone, Debug, Default)]
pub struct PendingNetworkSignals {
    pending_events: Arc<Mutex<Vec<NetworkClientEvent>>>,
}

impl PendingNetworkSignals {
    pub fn runtime_event_handler(&self) -> impl Fn(NetworkRuntimeEvent) + Send + Sync + 'static {
        let signals = self.clone();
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
            signals.push_event(mapped);
        }
    }

    pub fn drain_events(&self) -> Vec<NetworkClientEvent> {
        let mut events = self
            .pending_events
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        std::mem::take(&mut *events)
    }

    pub fn media_invalidation_handler(
        &self,
        logical_session_id: LogicalSessionId,
    ) -> Arc<dyn Fn() + Send + Sync> {
        let signals = self.clone();
        Arc::new(move || {
            signals.push_event(NetworkClientEvent::MediaInvalidated { logical_session_id });
        })
    }

    pub fn push_event(&self, event: NetworkClientEvent) {
        self.pending_events
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .push(event);
    }
}
