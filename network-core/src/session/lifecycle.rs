//! Retire bindings, cancel their requests and finalize session ownership.
use super::{Binding, CLOSE_NOTICE_TIMEOUT, DataGate, SessionInner, SessionState, StopPlan};
use crate::{NetworkClientError, SessionCloseReason, SessionLifecycleState};
use std::sync::{Arc, atomic::Ordering};

impl SessionState {
    fn owns_binding(&self, expected: &Binding) -> bool {
        self.binding
            .as_ref()
            .is_some_and(|binding| Arc::ptr_eq(&binding.retired, &expected.retired))
    }
}

impl Binding {
    pub(super) fn cleanup(self, reason: Option<SessionCloseReason>) {
        self.connection
            .evict_owner(self.owner_id, NetworkClientError::SessionUnavailable);
        self.release_wire(reason);
    }

    fn release_wire(self, reason: Option<SessionCloseReason>) {
        if self
            .connection
            .unregister_wire_session(self.wire_session_id, self.owner_id)
            && let Some(reason) = reason
            && self.connection.is_alive()
        {
            let _ = self.connection.send_notice(
                self.owner_id,
                self.wire_session_id,
                reason,
                Some(CLOSE_NOTICE_TIMEOUT),
            );
        }
    }
}

impl SessionInner {
    pub(crate) fn handle_connection_loss(
        self: &Arc<Self>,
        generation: u64,
        fatal: Option<NetworkClientError>,
    ) {
        if let Some(error) = fatal {
            // Initial open reports the error to its caller and owns rollback.
            // Test the generation and stop under the same lock so a delayed
            // callback cannot terminate a replacement that has become ready.
            let plan = self.stop_state(Some(error.clone()), |state| match state.lifecycle {
                SessionLifecycleState::Ready => state
                    .binding
                    .as_ref()
                    .is_some_and(|b| b.generation == generation),
                SessionLifecycleState::WaitingBinding => {
                    state.last_generation <= generation
                        && state
                            .opening
                            .as_ref()
                            .is_none_or(|o| o.connection.generation <= generation)
                }
                _ => false,
            });
            if let Some(plan) = plan {
                self.finish_stop(plan, None, Some(error));
            }
            return;
        }
        let binding = {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            let Some(binding) = state
                .binding
                .as_ref()
                .filter(|b| b.generation == generation)
                .cloned()
            else {
                return;
            };
            if state.lifecycle != SessionLifecycleState::Ready {
                state.last_generation = generation;
                state.last_connection_snapshot = Some(binding.connection.diagnostic_snapshot());
                state.take_binding();
                self.condvar.notify_all();
                return;
            }
            binding
        };
        self.lose_binding(
            &binding,
            NetworkClientError::Transport(format!("connection generation {generation} lost")),
            None,
        );
    }

    fn stop_state(
        &self,
        terminal_error: Option<NetworkClientError>,
        applies: impl FnOnce(&SessionState) -> bool,
    ) -> Option<StopPlan> {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        if matches!(
            state.lifecycle,
            SessionLifecycleState::Closed | SessionLifecycleState::Terminal
        ) || !applies(&state)
        {
            return None;
        }
        let binding = state.take_binding();
        let opening = state.opening.take();
        state.lifecycle = if terminal_error.is_some() {
            SessionLifecycleState::Terminal
        } else {
            SessionLifecycleState::Closed
        };
        state.terminal_error = terminal_error;
        state.data_gate = DataGate::Closed;
        self.stopped.store(true, Ordering::Release);
        if let Some(binding) = binding.as_ref() {
            state.last_generation = binding.generation;
            state.last_connection_snapshot = Some(binding.connection.diagnostic_snapshot());
        }
        self.condvar.notify_all();
        drop(state);
        if let Some(binding) = &binding {
            binding
                .connection
                .evict_owner(binding.owner_id, NetworkClientError::SessionUnavailable);
        } else if let Some(opening) = opening {
            opening
                .connection
                .evict_owner(opening.owner_id, NetworkClientError::SessionUnavailable);
        }
        Some(StopPlan { binding })
    }

    fn finish_stop(
        &self,
        plan: StopPlan,
        cleanup_reason: Option<SessionCloseReason>,
        emit_error: Option<NetworkClientError>,
    ) {
        let guard = self.endpoint.begin_cleanup();
        if let Some(runtime) = self.runtime.upgrade() {
            runtime.remove_session(self.logical_session_id);
        }
        self.workers.shutdown();
        if let Some(binding) = plan.binding {
            binding.release_wire(cleanup_reason);
        }
        {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            state.cleanup_done = true;
            self.condvar.notify_all();
        }
        drop(guard);
        if let Some(error) = emit_error
            && let Some(runtime) = self.runtime.upgrade()
        {
            runtime.emit_session_terminal(self.logical_session_id, error);
        }
    }

    pub(crate) fn wait_cleanup_done(&self) {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        while matches!(
            state.lifecycle,
            SessionLifecycleState::Closed | SessionLifecycleState::Terminal
        ) && !state.cleanup_done
        {
            state = self.condvar.wait(state).unwrap_or_else(|e| e.into_inner());
        }
    }

    pub(super) fn terminate_remote_binding(&self, binding: &Binding, reason: SessionCloseReason) {
        let error = super::notices::remote_error(reason);
        if let Some(plan) =
            self.stop_state(Some(error.clone()), |state| state.owns_binding(binding))
        {
            self.finish_stop(plan, None, Some(error));
        }
    }

    pub(crate) fn terminate(&self, error: NetworkClientError) {
        if let Some(plan) = self.stop_state(Some(error.clone()), |_| true) {
            self.finish_stop(plan, None, Some(error));
        }
    }

    pub(crate) fn abort_opening(self: &Arc<Self>) {
        let Some(plan) = self.stop_state(None, |_| true) else {
            return;
        };
        self.finish_stop(plan, Some(SessionCloseReason::NormalClose), None);
    }

    pub(crate) fn close_internal(self: &Arc<Self>) -> Result<(), NetworkClientError> {
        match self.stop_state(None, |_| true) {
            Some(plan) => {
                self.finish_stop(plan, Some(SessionCloseReason::NormalClose), None);
            }
            None => self.wait_cleanup_done(),
        }
        Ok(())
    }

    pub(crate) fn begin_hard_close(self: &Arc<Self>) -> Option<StopPlan> {
        self.stop_state(None, |_| true)
    }

    pub(crate) fn finish_hard_close(self: &Arc<Self>, plan: StopPlan) {
        self.finish_stop(plan, None, None);
    }

    pub(super) fn invalidate_binding(
        &self,
        binding: &Binding,
        error: NetworkClientError,
        close_reason: SessionCloseReason,
    ) -> NetworkClientError {
        self.lose_binding(binding, error, Some(close_reason))
    }

    pub(super) fn recover_route_binding(&self, binding: &Binding) {
        self.lose_binding(binding, NetworkClientError::SessionUnavailable, None);
    }

    // Late errors cannot affect a replacement, even on the same connection and wire id.
    fn lose_binding(
        &self,
        binding: &Binding,
        error: NetworkClientError,
        reason: Option<SessionCloseReason>,
    ) -> NetworkClientError {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        if state.lifecycle != SessionLifecycleState::Ready || !state.owns_binding(binding) {
            return error;
        }
        if !self.reconnect.is_auto() {
            drop(state);
            if let Some(plan) =
                self.stop_state(Some(error.clone()), |state| state.owns_binding(binding))
            {
                self.finish_stop(plan, reason, Some(error.clone()));
            }
            return error;
        }
        let taken = state.take_binding().expect("live ready binding");
        state.last_generation = taken.generation;
        state.last_connection_snapshot = Some(taken.connection.diagnostic_snapshot());
        state.lifecycle = SessionLifecycleState::WaitingBinding;
        // Finish the old close notice before opening a replacement on this connection.
        state.data_gate = DataGate::Retiring;
        self.condvar.notify_all();
        drop(state);
        taken.cleanup(reason);
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        if state.data_gate == DataGate::Retiring {
            state.data_gate = DataGate::Blocked;
            self.condvar.notify_all();
            drop(state);
            self.endpoint.request_recovery();
        }
        error
    }
}
