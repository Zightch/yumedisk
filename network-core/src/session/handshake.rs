//! Initial open and automatic recovery share authentication and negotiation.
use super::{
    Binding, DataGate, Opening, RestoreOutcome, SessionInner, SessionState, notices::remote_error,
};
use crate::{
    NetworkClientError, SessionCloseReason, SessionLifecycleState, SessionMetadata,
    connection::{Connection, ControlError, SessionObserver},
    error::is_control_timeout_error,
    protocol,
};
use std::sync::{Arc, Weak, atomic::AtomicBool};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum HandshakeFailureKind {
    Local,
    SessionRecoverable,
    SessionTerminal,
    Connection,
    Stopped,
    RemoteRetry,
    RemoteTerminal,
}

#[derive(Debug, Clone)]
struct HandshakeFailure {
    error: NetworkClientError,
    kind: HandshakeFailureKind,
}

impl HandshakeFailure {
    fn new(error: NetworkClientError, kind: HandshakeFailureKind) -> Self {
        Self { error, kind }
    }
}

impl SessionState {
    fn restore_outcome(&self) -> Option<RestoreOutcome> {
        match self.lifecycle {
            SessionLifecycleState::WaitingBinding => None,
            SessionLifecycleState::Ready => Some(RestoreOutcome::Ready),
            SessionLifecycleState::Opening => Some(RestoreOutcome::Retry),
            SessionLifecycleState::Closed => Some(RestoreOutcome::Closed),
            SessionLifecycleState::Terminal => Some(RestoreOutcome::Terminal),
        }
    }

    fn publish(
        &mut self,
        metadata: SessionMetadata,
        selected_version: u16,
    ) -> Result<usize, HandshakeFailure> {
        if let Some(previous) = self.metadata
            && (previous.disk_size_bytes != metadata.disk_size_bytes
                || previous.read_only != metadata.read_only)
        {
            return Err(HandshakeFailure::new(
                NetworkClientError::InvalidState("reconnect_metadata_mismatch"),
                HandshakeFailureKind::SessionTerminal,
            ));
        }
        let opening = self.opening.take().expect("publishing active handshake");
        self.metadata = Some(metadata);
        self.selected_version = selected_version;
        self.lifecycle = SessionLifecycleState::Ready;
        self.data_gate = DataGate::Open;
        Ok(opening.changes)
    }
}

impl SessionInner {
    fn session_observer_weak(self: &Arc<Self>) -> Weak<dyn SessionObserver> {
        let observer: Arc<dyn SessionObserver> = self.clone();
        Arc::downgrade(&observer)
    }

    pub(crate) fn initial_open(
        self: &Arc<Self>,
        connection: &Arc<Connection>,
    ) -> Result<(), NetworkClientError> {
        let control = self.begin_control()?;
        let changes = self
            .perform_handshake(connection)
            .map_err(|failure| failure.error)?;
        drop(control);
        self.emit_data_changed(changes);
        Ok(())
    }

    pub(crate) fn restore_on_connection(
        self: &Arc<Self>,
        connection: &Arc<Connection>,
    ) -> RestoreOutcome {
        let Ok(control) = self.begin_control() else {
            return self.restore_outcome_or(RestoreOutcome::Retry);
        };
        {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            if let Some(outcome) = state.restore_outcome() {
                return outcome;
            }
            if self.runtime_closing() {
                return RestoreOutcome::Closed;
            }
            state.reconnect_attempt_count = state.reconnect_attempt_count.saturating_add(1);
        }
        let result = self.perform_handshake(connection);
        drop(control);
        match result {
            Ok(changes) => {
                self.emit_data_changed(changes);
                RestoreOutcome::Ready
            }
            Err(failure) => self.restore_failure(connection, failure),
        }
    }

    fn restore_outcome_or(&self, fallback: RestoreOutcome) -> RestoreOutcome {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .restore_outcome()
            .unwrap_or(fallback)
    }

    fn restore_failure(
        self: &Arc<Self>,
        connection: &Arc<Connection>,
        failure: HandshakeFailure,
    ) -> RestoreOutcome {
        use HandshakeFailureKind::*;
        if self.runtime_closing() {
            return RestoreOutcome::Closed;
        }
        // Only auto sessions in WaitingBinding enter restoration. A failed
        // attempt has not published anything; the recovery loop owns retries.
        match failure.kind {
            Connection if !connection.is_alive() => {
                self.handle_connection_loss(connection.generation, None);
                self.restore_outcome_or(RestoreOutcome::ConnectionLost)
            }
            Connection if failure.error.is_retryable_recovery() => RestoreOutcome::Retry,
            Stopped | SessionRecoverable | RemoteRetry => {
                self.restore_outcome_or(RestoreOutcome::Retry)
            }
            Local | SessionTerminal | RemoteTerminal | Connection => {
                self.terminate(failure.error);
                self.restore_outcome_or(RestoreOutcome::Terminal)
            }
        }
    }

    fn check_open(&self, connection: &Connection) -> Result<(), HandshakeFailure> {
        if self.is_stopped() || self.runtime_closing() {
            return Err(HandshakeFailure::new(
                NetworkClientError::SessionUnavailable,
                HandshakeFailureKind::Stopped,
            ));
        }
        if !connection.is_alive() {
            return Err(HandshakeFailure::new(
                NetworkClientError::Transport("connection closed".to_owned()),
                HandshakeFailureKind::Connection,
            ));
        }
        Ok(())
    }

    fn perform_handshake(
        self: &Arc<Self>,
        connection: &Arc<Connection>,
    ) -> Result<usize, HandshakeFailure> {
        self.check_open(connection)?;
        // Validate the local offer before allocating a remote session.
        let advertised = self.codec.advertised_versions();
        let offer = protocol::CompactOffer::new(&advertised)
            .map_err(|error| HandshakeFailure::new(error, HandshakeFailureKind::Local))?;
        let lane = connection
            .acquire_open_lane(|| self.is_stopped() || self.runtime_closing())
            .map_err(|error| self.open_failure(error))?;
        let owner_id = connection.allocate_owner_id();
        {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            self.check_open(connection)?;
            state.opening = Some(Opening {
                connection: Arc::clone(connection),
                owner_id,
                close: None,
                changes: 0,
            });
        }
        let result = self
            .open_binding(connection, owner_id)
            .and_then(|binding| self.activate(&binding, &offer));
        drop(lane);
        result.map_err(|error| self.finish_failed_handshake(error))
    }

    fn open_failure(&self, error: NetworkClientError) -> HandshakeFailure {
        if self.is_stopped() || self.runtime_closing() {
            HandshakeFailure::new(
                NetworkClientError::SessionUnavailable,
                HandshakeFailureKind::Stopped,
            )
        } else {
            HandshakeFailure::new(error, HandshakeFailureKind::Connection)
        }
    }

    fn open_binding(
        self: &Arc<Self>,
        connection: &Arc<Connection>,
        owner_id: u64,
    ) -> Result<Binding, HandshakeFailure> {
        let grant = connection
            .authenticate(
                &self.credentials,
                owner_id,
                self.control_timeout,
                Some(&self.stopped),
            )
            .map_err(|error| self.open_failure(error))?;
        self.check_open(connection)
            .inspect_err(|_| connection.remove_auth_grant(grant.auth_id()))?;
        let wire_session_id = connection
            .open_session(
                &grant,
                owner_id,
                Some(self.session_observer_weak()),
                self.control_timeout,
                Some(&self.stopped),
            )
            .map_err(|error| self.open_failure(error))?;
        let binding = Binding {
            owner_id,
            connection: Arc::clone(connection),
            generation: connection.generation,
            wire_session_id,
            retired: Arc::new(AtomicBool::new(false)),
        };
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        if let Err(error) = self.check_open(connection) {
            drop(state);
            let reason = (!self.runtime_closing()).then_some(SessionCloseReason::NormalClose);
            binding.cleanup(reason);
            return Err(error);
        }
        state.binding = Some(binding.clone());
        state.last_generation = binding.generation;
        Ok(binding)
    }

    fn activate(
        self: &Arc<Self>,
        binding: &Binding,
        offer: &protocol::CompactOffer<'_>,
    ) -> Result<usize, HandshakeFailure> {
        let fail = |error| match error {
            ControlError::Request(error) if !is_control_timeout_error(&error) => {
                self.open_failure(error)
            }
            ControlError::Request(error) | ControlError::Response(error) => {
                HandshakeFailure::new(error, HandshakeFailureKind::SessionRecoverable)
            }
        };
        let check = |state: &SessionState| {
            self.check_open(&binding.connection)?;
            if state
                .opening
                .as_ref()
                .is_some_and(|opening| opening.close.is_some())
            {
                // The cleanup path consumes the remote reason under the same
                // lock as removal, including notices racing a failed request.
                return Err(HandshakeFailure::new(
                    NetworkClientError::SessionUnavailable,
                    HandshakeFailureKind::RemoteTerminal,
                ));
            }
            Ok(())
        };
        check(&self.state.lock().unwrap_or_else(|e| e.into_inner()))?;
        let control = self.control(binding);
        let selected = control.negotiate(offer).map_err(fail)?.selected_version;
        control.resume().map_err(fail)?;
        let metadata = control.describe().map_err(fail)?;

        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        check(&state)?;
        let changes = state.publish(metadata, selected)?;
        self.condvar.notify_all();
        Ok(changes)
    }

    fn finish_failed_handshake(&self, mut failure: HandshakeFailure) -> HandshakeFailure {
        use HandshakeFailureKind::*;
        let (opening, binding) = {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            let Some(opening) = state.opening.take() else {
                // Concurrent stop already owns cleanup.
                return failure;
            };
            (opening, state.take_binding())
        };
        let reason = if let Some(reason) = opening.close {
            let kind = match reason {
                SessionCloseReason::GatewayShutdown => {
                    self.endpoint
                        .handle_gateway_shutdown(opening.connection.generation);
                    Connection
                }
                SessionCloseReason::RouteLost => RemoteRetry,
                _ => RemoteTerminal,
            };
            failure = HandshakeFailure::new(remote_error(reason), kind);
            None
        } else if self.runtime_closing() {
            None
        } else {
            match failure.kind {
                SessionRecoverable | SessionTerminal | Local => {
                    Some(SessionCloseReason::ProtocolError)
                }
                Stopped | Connection => Some(SessionCloseReason::NormalClose),
                RemoteRetry | RemoteTerminal => None,
            }
        };
        if let Some(binding) = binding {
            binding.cleanup(reason);
        }
        failure
    }
}
