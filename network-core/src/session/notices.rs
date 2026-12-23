//! Dispatch only to the opening attempt or published binding that registered
//! the observer. Neither wire IDs nor logical IDs identify an attempt.
use super::{Binding, SessionInner, SessionState};
use crate::{
    NetworkClientError, SessionCloseReason, SessionLifecycleState, connection::SessionObserver,
};
use std::sync::{Arc, atomic::Ordering};

impl SessionState {
    fn live_binding(&self, generation: u64, owner_id: u64) -> Option<&Binding> {
        self.binding.as_ref().filter(|binding| {
            self.lifecycle == SessionLifecycleState::Ready
                && binding.generation == generation
                && binding.owner_id == owner_id
                && binding.connection.is_alive()
        })
    }
}

impl SessionObserver for SessionInner {
    fn on_data_changed_notice(&self, generation: u64, owner_id: u64) {
        {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            if let Some(opening) = &mut state.opening {
                if opening.connection.generation == generation && opening.owner_id == owner_id {
                    opening.changes += 1;
                }
                return;
            }
            if state.live_binding(generation, owner_id).is_none() {
                return;
            }
        }
        self.emit_data_changed(1);
    }

    fn on_close_notice(&self, generation: u64, owner_id: u64, reason: SessionCloseReason) {
        let binding = {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            if let Some(opening) = &mut state.opening {
                if opening.connection.generation != generation
                    || opening.owner_id != owner_id
                    || opening.close.is_some()
                {
                    return;
                }
                opening.close = Some(reason);
                let connection = Arc::clone(&opening.connection);
                let bound = state.binding.is_some();
                if let Some(binding) = &state.binding {
                    binding.retired.store(true, Ordering::Release);
                }
                let emit = bound && state.lifecycle == SessionLifecycleState::WaitingBinding;
                drop(state);
                connection.evict_owner(owner_id, NetworkClientError::SessionUnavailable);
                if emit && let Some(runtime) = self.runtime.upgrade() {
                    runtime.emit_remote_session_closed(self.logical_session_id, reason);
                }
                if reason == SessionCloseReason::GatewayShutdown {
                    self.endpoint.handle_gateway_shutdown(generation);
                }
                return;
            }
            let Some(binding) = state.live_binding(generation, owner_id) else {
                return;
            };
            binding.clone()
        };
        if let Some(runtime) = self.runtime.upgrade() {
            runtime.emit_remote_session_closed(self.logical_session_id, reason);
        }
        match reason {
            SessionCloseReason::GatewayShutdown => {
                self.endpoint.handle_gateway_shutdown(generation)
            }
            SessionCloseReason::RouteLost => self.recover_route_binding(&binding),
            _ => self.terminate_remote_binding(&binding, reason),
        }
    }
}

pub(super) fn remote_error(reason: SessionCloseReason) -> NetworkClientError {
    if reason == SessionCloseReason::ProtocolError {
        NetworkClientError::Protocol("remote protocol error".to_owned())
    } else {
        NetworkClientError::SessionUnavailable
    }
}
