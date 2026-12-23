//! Open, restore and refresh share one wire contract. Only Pause is queued
//! behind data and has no response deadline.
use super::{Binding, DataGate, SessionInner, SessionState, data::DataProgress};
use crate::connection::{Control, ControlError, RequestObserver};
use crate::{NetworkClientError, SessionCloseReason, SessionLifecycleState, protocol};
use std::sync::{Arc, MutexGuard, atomic::Ordering};

struct PauseAck {
    session: Arc<SessionInner>,
    binding: Binding,
}

impl RequestObserver for PauseAck {
    fn response_received(&self) -> Result<(), NetworkClientError> {
        // Check on the dispatcher, before later responses can change the count.
        let state = self.session.state.lock().unwrap_or_else(|e| e.into_inner());
        state.require_binding(&self.binding)?;
        state.progress.check_pause_ack()
    }
}

impl DataProgress {
    fn check_pause_ack(&self) -> Result<(), NetworkClientError> {
        if self.unanswered == 0 {
            return Ok(());
        }
        Err(NetworkClientError::Protocol(
            "pause acknowledgement arrived before old data responses".to_owned(),
        ))
    }
}

impl SessionState {
    fn require_binding(&self, binding: &Binding) -> Result<(), NetworkClientError> {
        if let Some(error) = self.stopped_error() {
            return Err(error);
        }
        if binding.retired.load(Ordering::Acquire) {
            return Err(NetworkClientError::SessionUnavailable);
        }
        Ok(())
    }
}

impl SessionInner {
    pub(super) fn control<'a>(&self, binding: &'a Binding) -> Control<'a> {
        Control {
            connection: &binding.connection,
            session_id: binding.wire_session_id,
            owner_id: binding.owner_id,
            timeout: self.control_timeout,
            cancel: Some(&binding.retired),
        }
    }

    fn drain<'a>(
        &'a self,
        mut state: MutexGuard<'a, SessionState>,
        binding: &Binding,
        done: impl Fn(&DataProgress) -> bool,
    ) -> Result<(), NetworkClientError> {
        loop {
            state.require_binding(binding)?;
            if done(&state.progress) {
                return Ok(());
            }
            state = self.condvar.wait(state).unwrap_or_else(|e| e.into_inner());
        }
    }

    fn handle_refresh_request_error(
        self: &Arc<Self>,
        binding: &Binding,
        error: NetworkClientError,
    ) -> NetworkClientError {
        if self.is_stopped() || self.runtime_closing() {
            return error;
        }
        if !binding.connection.is_alive() {
            self.handle_connection_loss(binding.generation, None);
            return error;
        }
        self.invalidate_binding(binding, error, SessionCloseReason::ProtocolError)
    }

    pub(crate) fn refresh_compact(self: &Arc<Self>) -> Result<(), NetworkClientError> {
        let _control = self.begin_control()?;
        {
            let state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            if let Some(error) = state.stopped_error() {
                return Err(error);
            }
            if state.lifecycle != SessionLifecycleState::Ready {
                return Err(NetworkClientError::InvalidState("session_not_ready"));
            }
        }
        // Local codec errors stay local and never pause, disconnect or notify.
        let advertised = self.codec.advertised_versions();

        let offer = protocol::CompactOffer::new(&advertised)?;
        let binding = {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            if let Some(error) = state.stopped_error() {
                return Err(error);
            }
            if state.lifecycle != SessionLifecycleState::Ready {
                return Err(NetworkClientError::InvalidState("session_not_ready"));
            }
            let binding = state
                .binding
                .clone()
                .ok_or(NetworkClientError::SessionUnavailable)?;
            state.data_gate = DataGate::Blocked;
            self.drain(state, &binding, |progress| progress.unsent == 0)?;
            binding
        };
        let fail = |error| match error {
            ControlError::Request(error) => self.handle_refresh_request_error(&binding, error),
            ControlError::Response(error) => {
                self.invalidate_binding(&binding, error, SessionCloseReason::ProtocolError)
            }
        };
        let control = self.control(&binding);
        control
            .pause(Some(Arc::new(PauseAck {
                session: Arc::clone(self),
                binding: binding.clone(),
            })))
            .map_err(fail)?;
        let state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        self.drain(state, &binding, |progress| progress.active == 0)?;
        let selected_version = control.negotiate(&offer).map_err(fail)?.selected_version;
        control.resume().map_err(fail)?;

        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        state.require_binding(&binding)?;
        if !binding.connection.is_alive() {
            return Err(NetworkClientError::SessionUnavailable);
        }
        state.selected_version = selected_version;
        state.data_gate = DataGate::Open;
        self.condvar.notify_all();
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn pause_result_cannot_be_repaired_by_later_response() {
        let mut progress = DataProgress {
            unanswered: 1,
            ..Default::default()
        };
        let early = progress.check_pause_ack();
        progress.unanswered = 0;
        assert!(matches!(early, Err(NetworkClientError::Protocol(_))));
        assert!(progress.check_pause_ack().is_ok());
    }
}
