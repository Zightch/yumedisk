//! A logical session that survives connection loss: it waits for a binding,
//! re-runs the open/describe handshake and reports terminal failure.

use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::TryLockError;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::time::Duration;
use std::time::Instant;

use crate::connection_authenticator::AuthCredentials;
use crate::connection_authenticator::ConnectionAuthenticator;
use crate::error::NetworkClientError;
use crate::gateway_connection::GatewayConnection;
use crate::protocol_client::SESSION_CLOSE_REASON_NORMAL_CLOSE;
use crate::protocol_client::SessionCloseNotice;
use crate::session_describer::SessionDescriber;
use crate::session_describer::SessionMetadata;
use crate::session_opener::SessionOpener;

use super::RECONNECT_STATE_CLOSING;
use super::RECONNECT_STATE_ONLINE;
use super::RECONNECT_STATE_RECONNECTING;
use super::RECONNECT_STATE_SUSPENDED;
use super::RECONNECT_STATE_TERMINAL;
use super::SessionBinding;
use super::coordinator::ReconnectCoordinator;
use super::runtime::GatewayRuntime;
use super::runtime::RuntimeSnapshot;
use super::snapshot::ReconnectSnapshot;

#[derive(Debug)]
pub(crate) struct ReconnectSession {
    pub(super) coordinator: Arc<ReconnectCoordinator>,
    pub(super) registration_key: u64,
    pub(super) logical_session_id: u64,
    pub(super) credentials: AuthCredentials,
    /// 当前要广告的 compact 版本集；重连必须复用最近一次重协商的结果。
    pub(super) compact_versions: Mutex<Vec<u16>>,
    pub(super) expected_metadata: SessionMetadata,
    pub(super) state: Mutex<ReconnectSessionState>,
    pub(super) wake: Condvar,
    pub(super) blocked_io: AtomicU64,
}

#[derive(Debug)]
pub(super) struct ReconnectSessionState {
    pub(super) phase: u8,
    pub(super) current: Option<SessionBinding>,
    pub(super) last_session_id: u64,
    pub(super) closing: bool,
    pub(super) terminal_error: Option<NetworkClientError>,
    pub(super) restore_requested: bool,
    pub(super) restore_attempt: u64,
    pub(super) last_restore_failure: Option<(u64, NetworkClientError)>,
}

impl ReconnectSession {
    pub(crate) fn commit_compact_versions(
        &self,
        binding: &SessionBinding,
        versions: &[u16],
    ) -> Result<(), NetworkClientError> {
        let state = self.state.lock().expect("reconnect state poisoned");
        if !state.current.as_ref().is_some_and(|b| {
            b.generation == binding.generation
                && b.session_id == binding.session_id
                && Arc::ptr_eq(&b.connection, &binding.connection)
        }) {
            return Err(NetworkClientError::SessionUnavailable);
        }
        *self
            .compact_versions
            .lock()
            .expect("reconnect compact versions poisoned") = versions.to_vec();
        Ok(())
    }

    pub(super) fn restore_on(
        &self,
        connection: &Arc<GatewayConnection>,
        generation: u64,
    ) -> Result<(), NetworkClientError> {
        let restore_attempt = {
            let mut state = self.state.lock().expect("reconnect state poisoned");
            if state.closing {
                return Err(NetworkClientError::SessionUnavailable);
            }
            if state.terminal_error.is_some() {
                return Err(NetworkClientError::InvalidState("reconnect_terminal"));
            }
            state.phase = RECONNECT_STATE_RECONNECTING;
            state.restore_attempt = state.restore_attempt.saturating_add(1).max(1);
            let restore_attempt = state.restore_attempt;
            state.last_restore_failure = None;
            restore_attempt
        };

        let result = self.coordinator.runtime.run_control(|| {
            if !connection.is_connected() {
                return Err(NetworkClientError::SessionUnavailable);
            }
            let authenticator = ConnectionAuthenticator::new(Arc::clone(connection));
            let grant = authenticator.authenticate_with_credentials(&self.credentials)?;
            let opener = SessionOpener::new(Arc::clone(connection));
            let compact_versions = self
                .compact_versions
                .lock()
                .expect("reconnect compact versions poisoned")
                .clone();
            let session_id = match opener.open(&grant, &compact_versions) {
                Ok(open_info) => open_info.session_id,
                Err(error) => {
                    if matches!(error, NetworkClientError::OpenRejected) {
                        connection.discard_auth_grant(grant.auth_id());
                    }
                    return Err(error);
                }
            };
            let metadata = match SessionDescriber::new(Arc::clone(connection)).describe(session_id)
            {
                Ok(metadata) => metadata,
                Err(error) => {
                    close_recovered_session(connection, session_id);
                    return Err(error);
                }
            };
            if metadata.disk_size_bytes != self.expected_metadata.disk_size_bytes
                || metadata.read_only != self.expected_metadata.read_only
            {
                close_recovered_session(connection, session_id);
                return Err(NetworkClientError::InvalidState(
                    "reconnect_metadata_mismatch",
                ));
            }
            Ok(session_id)
        });

        match result {
            Ok(session_id) => {
                let mut state = self.state.lock().expect("reconnect state poisoned");
                if state.closing {
                    connection.clear_session(session_id);
                    return Err(NetworkClientError::SessionUnavailable);
                }
                state.last_session_id = session_id;
                state.current = Some(SessionBinding {
                    connection: Arc::clone(connection),
                    session_id,
                    generation,
                });
                state.phase = RECONNECT_STATE_ONLINE;
                state.restore_requested = false;
                state.last_restore_failure = None;
                self.wake.notify_all();
                self.coordinator.runtime.notify_session_binding_ready(
                    self.logical_session_id,
                    generation,
                    session_id,
                );
                Ok(())
            }
            Err(error) => {
                let mut state = self.state.lock().expect("reconnect state poisoned");
                state.last_restore_failure = Some((restore_attempt, error.clone()));
                self.wake.notify_all();
                Err(error)
            }
        }
    }

    pub(super) fn connection_lost(&self, generation: u64) {
        let mut state = self.state.lock().expect("reconnect state poisoned");
        if state.closing || state.terminal_error.is_some() {
            return;
        }
        if state.current.is_none()
            || state
                .current
                .as_ref()
                .is_some_and(|binding| binding.generation == generation)
        {
            state.current = None;
            state.phase = RECONNECT_STATE_SUSPENDED;
            state.restore_requested = false;
        }
        self.wake.notify_all();
    }

    pub(crate) fn invalidate_binding(&self, binding: &SessionBinding) {
        self.lose_binding(binding.generation, Some(binding.session_id));
    }

    pub(crate) fn binding_lost(&self, generation: u64) -> bool {
        self.lose_binding(generation, None)
    }

    fn lose_binding(&self, generation: u64, session_id: Option<u64>) -> bool {
        {
            let mut state = self.state.lock().expect("reconnect state poisoned");
            if state.closing || state.terminal_error.is_some() {
                return false;
            }
            if !state.current.as_ref().is_some_and(|binding| {
                binding.generation == generation
                    && session_id.is_none_or(|id| id == binding.session_id)
            }) {
                return false;
            }
            state.current = None;
            state.phase = RECONNECT_STATE_SUSPENDED;
            state.restore_requested = true;
        }
        self.wake.notify_all();
        self.coordinator.request_session_restore();
        true
    }

    pub(super) fn take_restore_request(&self) -> bool {
        let mut state = self.state.lock().expect("reconnect state poisoned");
        if state.closing || state.terminal_error.is_some() || !state.restore_requested {
            return false;
        }
        state.restore_requested = false;
        true
    }

    pub(super) fn defer_restore(&self) {
        let mut state = self.state.lock().expect("reconnect state poisoned");
        if state.closing || state.terminal_error.is_some() {
            return;
        }
        state.current = None;
        state.phase = RECONNECT_STATE_SUSPENDED;
        state.restore_requested = true;
        self.wake.notify_all();
    }

    pub(crate) fn request_reconnect(&self, generation: u64) {
        self.coordinator.request_reconnect(generation);
    }

    pub(crate) fn request_reconnect_now(&self) {
        let generation = {
            let state = self.state.lock().expect("reconnect state poisoned");
            if state.closing || state.terminal_error.is_some() {
                return;
            }
            state
                .current
                .as_ref()
                .map(|binding| binding.generation)
                .unwrap_or(0)
        };
        self.coordinator.request_reconnect(generation);
    }

    pub(crate) fn runtime(&self) -> GatewayRuntime {
        self.coordinator.runtime.clone()
    }

    pub(crate) fn mark_terminal(&self, error: NetworkClientError) {
        let session_id = {
            let mut state = self.state.lock().expect("reconnect state poisoned");
            if state.closing || state.terminal_error.is_some() {
                return;
            }
            state.current = None;
            state.phase = RECONNECT_STATE_TERMINAL;
            state.terminal_error = Some(error.clone());
            state.restore_requested = false;
            state.last_session_id
        };
        self.wake.notify_all();
        self.coordinator
            .runtime
            .notify_logical_session_terminal(self.logical_session_id, error.clone());
        self.coordinator
            .runtime
            .notify_session_terminal(session_id, error);
    }

    pub(crate) fn wait_for_binding(&self) -> Result<SessionBinding, NetworkClientError> {
        let mut state = self.state.lock().expect("reconnect state poisoned");
        let mut counted = false;
        loop {
            if state.closing {
                if counted {
                    self.blocked_io.fetch_sub(1, Ordering::AcqRel);
                }
                return Err(NetworkClientError::SessionUnavailable);
            }
            if let Some(error) = state.terminal_error.clone() {
                if counted {
                    self.blocked_io.fetch_sub(1, Ordering::AcqRel);
                }
                return Err(error);
            }
            if let Some(binding) = state.current.clone()
                && binding.connection.is_connected()
                && binding.connection.is_session_active(binding.session_id)
            {
                if counted {
                    self.blocked_io.fetch_sub(1, Ordering::AcqRel);
                }
                return Ok(binding);
            }

            if !counted {
                self.blocked_io.fetch_add(1, Ordering::AcqRel);
                counted = true;
            }
            let generation = state
                .current
                .as_ref()
                .map(|binding| binding.generation)
                .unwrap_or(0);
            state.current = None;
            state.phase = RECONNECT_STATE_SUSPENDED;
            drop(state);
            if self.coordinator.runtime.connection().is_some() {
                let restore_session = {
                    let mut state = self.state.lock().expect("reconnect state poisoned");
                    if state.closing || state.terminal_error.is_some() || state.current.is_some() {
                        false
                    } else {
                        state.restore_requested = true;
                        true
                    }
                };
                if restore_session {
                    self.coordinator.request_session_restore();
                }
            } else {
                self.coordinator.request_reconnect(generation);
            }
            state = self.state.lock().expect("reconnect state poisoned");
            if state.closing || state.terminal_error.is_some() || state.current.is_some() {
                continue;
            }
            state = self.wake.wait(state).expect("reconnect state poisoned");
        }
    }

    pub(crate) fn wait_for_current_binding(
        &self,
        timeout: Duration,
    ) -> Result<SessionBinding, NetworkClientError> {
        let deadline = Instant::now() + timeout;
        let runtime = self.coordinator.runtime.clone();
        let (observed_endpoint_attempt, observed_endpoint_attempt_active) =
            runtime.connection_attempt_state();
        let mut state = self.state.lock().expect("reconnect state poisoned");
        if let Some(binding) = state.current.clone()
            && binding.connection.is_connected()
            && binding.connection.is_session_active(binding.session_id)
        {
            return Ok(binding);
        }
        if state.closing {
            return Err(NetworkClientError::SessionUnavailable);
        }
        if let Some(error) = state.terminal_error.clone() {
            return Err(error);
        }

        let waiting_for_active_attempt = state.phase == RECONNECT_STATE_RECONNECTING;
        let observed_attempt = state.restore_attempt;
        let expected_attempt = if waiting_for_active_attempt {
            observed_attempt
        } else {
            observed_attempt.saturating_add(1).max(1)
        };
        let generation = state
            .current
            .as_ref()
            .map(|binding| binding.generation)
            .unwrap_or(0);
        if !waiting_for_active_attempt {
            state.current = None;
            state.phase = RECONNECT_STATE_SUSPENDED;
            state.restore_requested = true;
        }
        drop(state);

        if waiting_for_active_attempt {
            // The reconnect worker already owns this round. Only observe it.
        } else if self.coordinator.runtime.connection().is_some() {
            self.coordinator.request_session_restore();
        } else {
            self.coordinator.request_reconnect(generation);
        }

        loop {
            /* 会话状态检查只在持有会话锁时做，检查完就释放。runtime 的
            `connection_attempt_failure_after` 和 `next_work` 的
            `session.is_closed()` 分别取 runtime 锁与会话锁；若在持有会话
            锁时去取 runtime 锁，会和重连 worker 形成 ABBA 死锁。 */
            {
                let state = self.state.lock().expect("reconnect state poisoned");
                if state.closing {
                    return Err(NetworkClientError::SessionUnavailable);
                }
                if let Some(error) = state.terminal_error.clone() {
                    return Err(error);
                }
                if let Some(binding) = state.current.clone()
                    && binding.connection.is_connected()
                    && binding.connection.is_session_active(binding.session_id)
                {
                    return Ok(binding);
                }
                let failed_current_attempt =
                    state
                        .last_restore_failure
                        .as_ref()
                        .is_some_and(|(attempt, _)| {
                            if waiting_for_active_attempt {
                                *attempt == expected_attempt
                            } else {
                                *attempt >= expected_attempt && *attempt > observed_attempt
                            }
                        });
                if failed_current_attempt {
                    return Err(state
                        .last_restore_failure
                        .as_ref()
                        .expect("restore failure should exist")
                        .1
                        .clone());
                }
            }

            if let Some(error) = runtime.connection_attempt_failure_after(
                observed_endpoint_attempt,
                observed_endpoint_attempt_active,
            ) {
                return Err(error);
            }

            let state = self.state.lock().expect("reconnect state poisoned");
            let remaining = deadline.saturating_duration_since(std::time::Instant::now());
            if remaining.is_zero() {
                return Err(NetworkClientError::SessionUnavailable);
            }
            let wait_duration = remaining.min(Duration::from_millis(25));
            let (_state, wait_result) = self
                .wake
                .wait_timeout(state, wait_duration)
                .expect("reconnect state poisoned");
            if wait_result.timed_out() && wait_duration >= remaining {
                return Err(NetworkClientError::SessionUnavailable);
            }
        }
    }

    pub(crate) fn try_current_binding(&self) -> Result<SessionBinding, NetworkClientError> {
        let state = self.state.lock().expect("reconnect state poisoned");
        if state.closing {
            return Err(NetworkClientError::SessionUnavailable);
        }
        if let Some(error) = state.terminal_error.clone() {
            return Err(error);
        }
        state
            .current
            .clone()
            .filter(|binding| {
                binding.connection.is_connected()
                    && binding.connection.is_session_active(binding.session_id)
            })
            .ok_or(NetworkClientError::SessionUnavailable)
    }

    pub(crate) fn current_connection(&self) -> Option<Arc<GatewayConnection>> {
        self.state
            .lock()
            .expect("reconnect state poisoned")
            .current
            .as_ref()
            .map(|binding| Arc::clone(&binding.connection))
    }

    pub(crate) fn close(&self) {
        let binding = {
            let mut state = self.state.lock().expect("reconnect state poisoned");
            if state.closing {
                return;
            }
            state.closing = true;
            state.phase = RECONNECT_STATE_CLOSING;
            state.restore_requested = false;
            let binding = state.current.take();
            self.wake.notify_all();
            binding
        };
        self.coordinator.unregister_session(self.registration_key);
        if let Some(binding) = binding {
            if binding.connection.is_connected()
                && binding.connection.is_session_active(binding.session_id)
            {
                let _ = binding
                    .connection
                    .send_session_close_notice_and_wait(SessionCloseNotice {
                        session_id: binding.session_id,
                        reason_code: SESSION_CLOSE_REASON_NORMAL_CLOSE,
                    });
                binding.connection.clear_session(binding.session_id);
            }
        }
    }

    pub(super) fn force_close_from_runtime(&self) {
        let mut state = self.state.lock().expect("reconnect state poisoned");
        state.closing = true;
        state.phase = RECONNECT_STATE_CLOSING;
        state.current = None;
        state.restore_requested = false;
        self.wake.notify_all();
    }

    pub(crate) fn is_closed(&self) -> bool {
        let state = self.state.lock().expect("reconnect state poisoned");
        state.closing || state.terminal_error.is_some()
    }

    pub(crate) fn is_reconnecting(&self) -> bool {
        let state = self.state.lock().expect("reconnect state poisoned");
        !state.closing
            && state.terminal_error.is_none()
            && matches!(
                state.phase,
                RECONNECT_STATE_SUSPENDED | RECONNECT_STATE_RECONNECTING
            )
    }

    pub(crate) fn is_terminal(&self) -> bool {
        self.state
            .lock()
            .expect("reconnect state poisoned")
            .terminal_error
            .is_some()
    }

    pub(crate) fn is_connection_alive(&self) -> bool {
        self.state
            .lock()
            .expect("reconnect state poisoned")
            .current
            .as_ref()
            .is_some_and(|binding| binding.connection.is_connected())
    }

    pub(crate) fn session_id(&self) -> Option<u64> {
        let state = self.state.lock().expect("reconnect state poisoned");
        Some(
            state
                .current
                .as_ref()
                .map(|binding| binding.session_id)
                .unwrap_or(state.last_session_id),
        )
    }

    pub(crate) fn try_snapshot(&self) -> ReconnectSnapshot {
        let runtime = self.coordinator.runtime.runtime_snapshot();
        match self.state.try_lock() {
            Ok(state) => ReconnectSnapshot::from_state(
                &state,
                runtime,
                self.blocked_io.load(Ordering::Acquire),
            ),
            Err(TryLockError::WouldBlock) => ReconnectSnapshot {
                phase: runtime.phase,
                generation: runtime.generation,
                attempt_count: runtime.attempt_count,
                blocked_io: self.blocked_io.load(Ordering::Acquire),
                ..ReconnectSnapshot::default()
            },
            Err(TryLockError::Poisoned(error)) => ReconnectSnapshot::from_state(
                &error.into_inner(),
                runtime,
                self.blocked_io.load(Ordering::Acquire),
            ),
        }
    }
}

impl ReconnectSnapshot {
    pub(super) fn from_state(
        state: &ReconnectSessionState,
        runtime: RuntimeSnapshot,
        blocked_io: u64,
    ) -> Self {
        let current = state.current.clone();
        Self {
            phase: if state.closing {
                RECONNECT_STATE_CLOSING
            } else if state.terminal_error.is_some() {
                RECONNECT_STATE_TERMINAL
            } else if current.is_some() {
                state.phase
            } else {
                runtime.phase
            },
            generation: current
                .as_ref()
                .map(|binding| binding.generation)
                .unwrap_or(runtime.generation),
            attempt_count: runtime.attempt_count,
            blocked_io,
            session_id: current
                .as_ref()
                .map(|binding| binding.session_id)
                .unwrap_or(state.last_session_id),
            connection: current,
            terminal_error: state.terminal_error.clone(),
        }
    }
}

pub(super) fn is_reconnect_retryable(error: &NetworkClientError) -> bool {
    matches!(
        error,
        NetworkClientError::OpenRejected
            | NetworkClientError::SessionUnavailable
            | NetworkClientError::Transport(_)
    )
}

pub(super) fn is_session_restore_retryable(error: &NetworkClientError) -> bool {
    matches!(
        error,
        NetworkClientError::UnauthorizedDisk { .. }
            | NetworkClientError::OpenRejected
            | NetworkClientError::SessionUnavailable
    )
}

pub(super) fn is_reconnectable_connection_error(error: &NetworkClientError) -> bool {
    matches!(
        error,
        NetworkClientError::SessionUnavailable | NetworkClientError::Transport(_)
    )
}

pub(super) fn close_recovered_session(connection: &Arc<GatewayConnection>, session_id: u64) {
    if connection.is_connected() && connection.is_session_active(session_id) {
        let _ = connection.send_session_close_notice(SessionCloseNotice {
            session_id,
            reason_code: SESSION_CLOSE_REASON_NORMAL_CLOSE,
        });
        connection.clear_session(session_id);
    }
}
