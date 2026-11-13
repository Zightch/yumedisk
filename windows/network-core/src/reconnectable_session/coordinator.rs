//! Recovery worker for one endpoint runtime: it reconnects the endpoint and
//! restores the logical sessions that were bound to it.

use std::collections::BTreeMap;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::Weak;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::thread;
use std::time::Duration;

use crate::connection_authenticator::AuthCredentials;
use crate::error::NetworkClientError;
use crate::gateway_connection::GatewayConnection;
use crate::session_describer::SessionMetadata;

use super::RECONNECT_INITIAL_BACKOFF;
use super::RECONNECT_MAX_BACKOFF;
use super::RECONNECT_STATE_ONLINE;
use super::RECONNECT_STATE_RECONNECTING;
use super::SessionBinding;
use super::runtime::GatewayRuntime;
use super::runtime::RuntimeBinding;
use super::session::ReconnectSession;
use super::session::ReconnectSessionState;
use super::session::is_reconnect_retryable;
use super::session::is_session_restore_retryable;

#[derive(Debug)]
pub(crate) struct ReconnectCoordinator {
    pub(super) runtime: GatewayRuntime,
    pub(super) sessions: Mutex<BTreeMap<u64, Weak<ReconnectSession>>>,
    pub(super) next_session_key: AtomicU64,
    pub(super) worker_started: AtomicBool,
    pub(super) session_restore_requested: AtomicBool,
}

pub(super) enum RecoveryWork {
    ReconnectEndpoint { generation: u64, attempt: u64 },
    RestoreSessions(RuntimeBinding),
}

impl ReconnectCoordinator {
    pub(super) fn new(runtime: GatewayRuntime) -> Arc<Self> {
        Arc::new(Self {
            runtime,
            sessions: Mutex::new(BTreeMap::new()),
            next_session_key: AtomicU64::new(1),
            worker_started: AtomicBool::new(false),
            session_restore_requested: AtomicBool::new(false),
        })
    }

    pub(super) fn register_session(
        self: &Arc<Self>,
        logical_session_id: u64,
        connection: Arc<GatewayConnection>,
        session_id: u64,
        credentials: AuthCredentials,
        compact_versions: Vec<u16>,
        expected_metadata: SessionMetadata,
    ) -> Result<Arc<ReconnectSession>, NetworkClientError> {
        let binding = {
            let state = self
                .runtime
                .inner
                .state
                .lock()
                .expect("gateway runtime poisoned");
            let Some(binding) = state.current.as_ref() else {
                return Err(NetworkClientError::SessionUnavailable);
            };
            if state.closing
                || !Arc::ptr_eq(&binding.connection, &connection)
                || !connection.is_connected()
                || !connection.is_session_active(session_id)
            {
                return Err(NetworkClientError::SessionUnavailable);
            }
            RuntimeBinding {
                connection: Arc::clone(&binding.connection),
                generation: binding.generation,
            }
        };

        let registration_key = self.next_session_key.fetch_add(1, Ordering::Relaxed);
        let session = Arc::new(ReconnectSession {
            coordinator: Arc::clone(self),
            registration_key,
            logical_session_id,
            credentials,
            compact_versions: Mutex::new(compact_versions),
            expected_metadata,
            state: Mutex::new(ReconnectSessionState {
                phase: RECONNECT_STATE_ONLINE,
                current: Some(SessionBinding {
                    connection: binding.connection,
                    session_id,
                    generation: binding.generation,
                }),
                last_session_id: session_id,
                closing: false,
                terminal_error: None,
                restore_requested: false,
                restore_attempt: 0,
                last_restore_failure: None,
            }),
            wake: Condvar::new(),
            blocked_io: AtomicU64::new(0),
        });

        // Serialize registration with the worker's no-session exit.  The
        // physical runtime owns this state boundary; the coordinator owns
        // only logical session registrations and recovery decisions.
        {
            let state = self
                .runtime
                .inner
                .state
                .lock()
                .expect("gateway runtime poisoned");
            let current_matches = state.current.as_ref().is_some_and(|current| {
                current.generation == binding.generation
                    && Arc::ptr_eq(&current.connection, &connection)
            });
            if state.closing
                || !current_matches
                || !connection.is_connected()
                || !connection.is_session_active(session_id)
            {
                return Err(NetworkClientError::SessionUnavailable);
            }
            self.sessions
                .lock()
                .expect("reconnect sessions poisoned")
                .insert(registration_key, Arc::downgrade(&session));
        }

        if let Err(error) = self.start_worker() {
            self.unregister_session(registration_key);
            return Err(error);
        }
        Ok(session)
    }

    pub(super) fn start_worker(self: &Arc<Self>) -> Result<(), NetworkClientError> {
        if self
            .worker_started
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            return Ok(());
        }
        let coordinator = Arc::clone(self);
        thread::Builder::new()
            .name("yumedisk-reconnect".to_string())
            .spawn(move || coordinator.run_worker())
            .map(|_| ())
            .map_err(|error| {
                self.worker_started.store(false, Ordering::Release);
                NetworkClientError::Transport(format!("reconnect-worker-spawn: {error}"))
            })
    }

    pub(super) fn run_worker(self: Arc<Self>) {
        let mut endpoint_backoff = RECONNECT_INITIAL_BACKOFF;
        let mut session_backoff = RECONNECT_INITIAL_BACKOFF;
        loop {
            let Some(work) = self.next_work() else {
                return;
            };

            match work {
                RecoveryWork::ReconnectEndpoint {
                    generation,
                    attempt,
                } => {
                    self.runtime
                        .notify_connection_recovering(generation, attempt);
                    let connection = GatewayConnection::new(self.runtime.inner.server_url.clone());
                    self.runtime.configure_connection(&connection, generation);
                    let result =
                        self.restore_sessions(connection.clone(), generation, endpoint_backoff);
                    match result {
                        Ok(()) => {
                            endpoint_backoff = RECONNECT_INITIAL_BACKOFF;
                            session_backoff = RECONNECT_INITIAL_BACKOFF;
                            let mut state = self
                                .runtime
                                .inner
                                .state
                                .lock()
                                .expect("gateway runtime poisoned");
                            if !state.closing && state.current.is_some() {
                                state.phase = RECONNECT_STATE_ONLINE;
                            }
                            self.runtime.inner.wake.notify_all();
                        }
                        Err(error) if is_reconnect_retryable(&error) => {
                            let _ = connection.close();
                            self.runtime
                                .drop_current_connection(generation, Some(error));
                            if !self.runtime.wait_before_retry(endpoint_backoff) {
                                self.worker_finished();
                                return;
                            }
                            endpoint_backoff = endpoint_backoff
                                .saturating_mul(2)
                                .min(RECONNECT_MAX_BACKOFF);
                        }
                        Err(error) => {
                            let _ = connection.close();
                            self.mark_all_terminal(error);
                            self.worker_finished();
                            return;
                        }
                    }
                }
                RecoveryWork::RestoreSessions(binding) => {
                    match self.restore_requested_sessions(&binding) {
                        Ok(false) => session_backoff = RECONNECT_INITIAL_BACKOFF,
                        Ok(true) => {
                            if self.runtime.wait_on_current(session_backoff).is_err() {
                                self.runtime.request_reconnect(binding.generation);
                            }
                            session_backoff =
                                session_backoff.saturating_mul(2).min(RECONNECT_MAX_BACKOFF);
                        }
                        Err(_) => self.runtime.request_reconnect(binding.generation),
                    }
                }
            }
        }
    }

    pub(super) fn next_work(&self) -> Option<RecoveryWork> {
        let mut state = self
            .runtime
            .inner
            .state
            .lock()
            .expect("gateway runtime poisoned");
        loop {
            if state.closing || !self.has_open_sessions() {
                // Publish worker termination while holding the same runtime
                // lock used by registration. A concurrent registration will
                // therefore either observe this worker or start its successor.
                self.worker_started.store(false, Ordering::Release);
                return None;
            }
            if state.reconnect_requested {
                state.reconnect_requested = false;
                state.phase = RECONNECT_STATE_RECONNECTING;
                state.next_generation = state.next_generation.saturating_add(1);
                state.attempt_count = state.attempt_count.saturating_add(1);
                self.session_restore_requested
                    .store(false, Ordering::Release);
                return Some(RecoveryWork::ReconnectEndpoint {
                    generation: state.next_generation,
                    attempt: state.attempt_count,
                });
            }
            if self.session_restore_requested.swap(false, Ordering::AcqRel) {
                if let Some(binding) = state
                    .current
                    .as_ref()
                    .filter(|binding| binding.connection.is_connected())
                    .cloned()
                {
                    return Some(RecoveryWork::RestoreSessions(binding));
                }
                state.reconnect_requested = true;
                continue;
            }
            state = self
                .runtime
                .inner
                .wake
                .wait(state)
                .expect("gateway runtime poisoned");
        }
    }

    pub(super) fn restore_requested_sessions(
        &self,
        binding: &RuntimeBinding,
    ) -> Result<bool, NetworkClientError> {
        if !self
            .runtime
            .candidate_is_current(&binding.connection, binding.generation)
        {
            return Err(NetworkClientError::SessionUnavailable);
        }

        let pending = self
            .session_list()
            .into_iter()
            .filter(|session| session.take_restore_request())
            .collect::<Vec<_>>();
        let mut retry = false;
        for session in pending {
            if !self
                .runtime
                .candidate_is_current(&binding.connection, binding.generation)
            {
                session.defer_restore();
                return Err(NetworkClientError::SessionUnavailable);
            }
            match session.restore_on(&binding.connection, binding.generation) {
                Ok(()) => {}
                Err(error) if is_session_restore_retryable(&error) => {
                    session.defer_restore();
                    retry = true;
                }
                Err(NetworkClientError::Transport(error)) => {
                    session.defer_restore();
                    return Err(NetworkClientError::Transport(error));
                }
                Err(error) => session.mark_terminal(error),
            }
        }
        if retry {
            self.session_restore_requested
                .store(true, Ordering::Release);
        }
        Ok(retry)
    }

    pub(super) fn restore_sessions(
        &self,
        connection: Arc<GatewayConnection>,
        generation: u64,
        backoff: Duration,
    ) -> Result<(), NetworkClientError> {
        self.runtime
            .connect_replacement(connection.clone(), generation)?;

        let mut pending = self.session_list();
        while !pending.is_empty() {
            if !self.runtime.candidate_is_current(&connection, generation) {
                return Err(NetworkClientError::SessionUnavailable);
            }
            let mut retry = Vec::new();
            for session in pending {
                if session.is_closed() {
                    continue;
                }
                match session.restore_on(&connection, generation) {
                    Ok(()) => {}
                    Err(error) if is_reconnect_retryable(&error) => retry.push(session),
                    Err(error) => session.mark_terminal(error),
                }
            }
            if retry.is_empty() {
                return Ok(());
            }
            pending = retry;
            self.runtime.wait_on_current(backoff)?;
        }
        Ok(())
    }

    pub(super) fn worker_finished(&self) {
        self.worker_started.store(false, Ordering::Release);
    }

    pub(super) fn has_open_sessions(&self) -> bool {
        self.session_list()
            .into_iter()
            .any(|session| !session.is_closed())
    }

    pub(super) fn session_list(&self) -> Vec<Arc<ReconnectSession>> {
        let mut sessions = self.sessions.lock().expect("reconnect sessions poisoned");
        let mut live = Vec::with_capacity(sessions.len());
        sessions.retain(|_, weak| {
            let Some(session) = weak.upgrade() else {
                return false;
            };
            live.push(session);
            true
        });
        live
    }

    pub(super) fn unregister_session(&self, registration_key: u64) {
        self.sessions
            .lock()
            .expect("reconnect sessions poisoned")
            .remove(&registration_key);
        self.runtime.inner.wake.notify_all();
    }

    pub(super) fn connection_lost(&self, generation: u64) {
        for session in self.session_list() {
            session.connection_lost(generation);
        }
    }

    pub(super) fn mark_all_terminal(&self, error: NetworkClientError) {
        for session in self.session_list() {
            session.mark_terminal(error.clone());
        }
    }

    pub(super) fn force_close_sessions(&self) {
        for session in self.session_list() {
            session.force_close_from_runtime();
        }
    }

    pub(super) fn request_reconnect(&self, generation: u64) {
        self.runtime.request_reconnect(generation);
    }

    pub(super) fn request_session_restore(&self) {
        // Synchronize the predicate update with the condition-variable wait.
        // Without this lock, notify_all could run after next_work checks the
        // flag but immediately before it sleeps, leaving recovery stranded.
        let _state = self
            .runtime
            .inner
            .state
            .lock()
            .expect("gateway runtime poisoned");
        self.session_restore_requested
            .store(true, Ordering::Release);
        self.runtime.inner.wake.notify_all();
    }
}
