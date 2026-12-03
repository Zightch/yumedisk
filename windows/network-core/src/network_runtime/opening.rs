//! Session open and endpoint acquire: reserve a logical session, bring the
//! endpoint up, run the authentication/open/describe handshake and publish the
//! resulting `DiskSession`.

use std::sync::Condvar;
use std::sync::atomic::AtomicUsize;
use std::time::Instant;

use crate::gateway_connection::GatewayConnection;
use crate::matrix_runtime::ConnectionGeneration;
use crate::matrix_runtime::EndpointPhase;
use crate::matrix_runtime::SessionPhase;
use crate::protocol_client::SESSION_CLOSE_REASON_NORMAL_CLOSE;
use crate::protocol_client::SessionCloseNotice;
use crate::reconnectable_session::GatewayRuntime;
use crate::session_describer::SessionDescriber;
use crate::session_opener::SessionOpener;

use super::*;

impl NetworkRuntime {
    pub fn open_session(
        &self,
        request: NetworkSessionRequest,
    ) -> Result<OpenedNetworkSession, NetworkClientError> {
        self.open_session_with_setup(request, |_| {})
    }

    pub fn open_session_one_shot(
        &self,
        mut request: NetworkSessionRequest,
    ) -> Result<OpenedNetworkSession, NetworkClientError> {
        request.reconnect = ReconnectPolicy::Disabled;
        self.open_session_with_setup_and_phase(request, |_| {}, true)
    }

    pub fn open_session_with_setup(
        &self,
        request: NetworkSessionRequest,
        setup: impl FnOnce(&GatewayRuntime),
    ) -> Result<OpenedNetworkSession, NetworkClientError> {
        self.open_session_with_setup_and_phase(request, setup, false)
    }

    pub(super) fn open_session_with_setup_and_phase(
        &self,
        request: NetworkSessionRequest,
        setup: impl FnOnce(&GatewayRuntime),
        one_shot: bool,
    ) -> Result<OpenedNetworkSession, NetworkClientError> {
        let logical_id = request.logical_session_id;
        let endpoint = EndpointKey::new(&request.server_url);
        self.reserve_session(logical_id, endpoint.clone())?;
        let acquired = match self.acquire_with_setup_and_phase(&request.server_url, setup, one_shot)
        {
            Ok(acquired) => acquired,
            Err(error) => {
                self.release_pending_session(logical_id);
                self.release_endpoint_if_idle(&endpoint);
                return Err(error);
            }
        };

        if self.is_closing() {
            self.release_pending_session(logical_id);
            drop(acquired);
            self.release_endpoint_if_idle(&endpoint);
            return Err(NetworkClientError::SessionUnavailable);
        }

        if let Err(error) = self.register_matrix_session(logical_id, &endpoint, request.reconnect) {
            self.release_pending_session(logical_id);
            drop(acquired);
            self.release_endpoint_if_idle(&endpoint);
            return Err(error);
        }

        let handshake = acquired.runtime.run_control(|| {
            if !is_current_connection(&acquired.runtime, &acquired.connection) {
                return Err(NetworkClientError::SessionUnavailable);
            }

            let authenticator = crate::connection_authenticator::ConnectionAuthenticator::new(
                Arc::clone(&acquired.connection),
            );
            let grant = authenticator.authenticate_with_credentials(&request.credentials)?;
            let open_info = SessionOpener::new(Arc::clone(&acquired.connection))
                .open(&grant, &request.compact_versions)?;
            let session_id = open_info.session_id;
            let metadata = match SessionDescriber::new(Arc::clone(&acquired.connection))
                .describe(session_id)
            {
                Ok(metadata) => metadata,
                Err(error) => {
                    close_open_session(&acquired.connection, session_id);
                    return Err(error);
                }
            };
            Ok((grant, session_id, metadata))
        });

        let (grant, session_id, metadata) = match handshake {
            Ok(result) => result,
            Err(error) => {
                self.remove_matrix_session(logical_id);
                self.release_pending_session(logical_id);
                drop(acquired);
                self.release_endpoint_if_idle(&endpoint);
                return Err(error);
            }
        };

        if !is_current_connection(&acquired.runtime, &acquired.connection) {
            close_open_session(&acquired.connection, session_id);
            self.remove_matrix_session(logical_id);
            self.release_pending_session(logical_id);
            drop(acquired);
            self.release_endpoint_if_idle(&endpoint);
            return Err(NetworkClientError::SessionUnavailable);
        }

        let reconnect_policy = request.reconnect;
        let session = match reconnect_policy {
            ReconnectPolicy::Auto => {
                DiskSession::new_with_auto_reconnect_in_runtime_for_logical_id(
                    logical_id.get(),
                    Arc::clone(&acquired.connection),
                    session_id,
                    request.runtime_config,
                    request.credentials,
                    request.compact_versions,
                    metadata,
                    acquired.runtime.clone(),
                )
            }
            ReconnectPolicy::Disabled => DiskSession::new(
                Arc::clone(&acquired.connection),
                session_id,
                request.runtime_config,
            ),
        };
        let session = match session {
            Ok(session) => session,
            Err(error) => {
                close_open_session(&acquired.connection, session_id);
                self.remove_matrix_session(logical_id);
                self.release_pending_session(logical_id);
                drop(acquired);
                self.release_endpoint_if_idle(&endpoint);
                return Err(error);
            }
        };

        if reconnect_policy == ReconnectPolicy::Disabled {
            let weak_inner = Arc::downgrade(&self.inner);
            session.set_terminal_handler(Some(Arc::new(move |error| {
                if let Some(inner) = weak_inner.upgrade() {
                    NetworkRuntime { inner }.mark_session_terminal(logical_id, error);
                }
            })));
        }

        if let Err(error) = self.bind_matrix_session(logical_id, acquired.generation, session_id) {
            let _ = session.close();
            self.remove_matrix_session(logical_id);
            self.release_pending_session(logical_id);
            drop(acquired);
            self.release_endpoint_if_idle(&endpoint);
            return Err(error);
        }

        let opened = OpenedNetworkSession {
            logical_session_id: logical_id,
            endpoint: endpoint.clone(),
            disk_id: grant.disk_id().to_owned(),
            metadata,
            session: session.clone(),
        };
        let published = {
            let closing = self
                .inner
                .closing
                .lock()
                .expect("network runtime closing poisoned");
            if *closing {
                false
            } else {
                self.inner
                    .sessions
                    .lock()
                    .expect("network runtime sessions poisoned")
                    .insert(
                        logical_id,
                        LogicalSessionRecord {
                            endpoint: endpoint.clone(),
                            session: session.clone(),
                        },
                    );
                true
            }
        };
        if !published {
            let _ = session.close();
            self.remove_matrix_session(logical_id);
            self.release_pending_session(logical_id);
            drop(acquired);
            self.release_endpoint_if_idle(&endpoint);
            return Err(NetworkClientError::SessionUnavailable);
        }
        self.release_pending_session(logical_id);
        Ok(opened)
    }

    pub fn acquire_with_setup(
        &self,
        server_url: &ServerUrl,
        setup: impl FnOnce(&GatewayRuntime),
    ) -> Result<AcquiredEndpoint, NetworkClientError> {
        self.acquire_with_setup_and_phase(server_url, setup, false)
    }

    pub(super) fn acquire_with_setup_and_phase(
        &self,
        server_url: &ServerUrl,
        setup: impl FnOnce(&GatewayRuntime),
        one_shot: bool,
    ) -> Result<AcquiredEndpoint, NetworkClientError> {
        let key = EndpointKey::new(server_url);
        let (entry, lease) = {
            let closing = self
                .inner
                .closing
                .lock()
                .expect("network runtime closing poisoned");
            if *closing {
                return Err(NetworkClientError::SessionUnavailable);
            }
            let mut endpoints = self
                .inner
                .endpoints
                .lock()
                .expect("network runtime endpoints poisoned");
            let entry = Arc::clone(endpoints.entry(key.clone()).or_insert_with(|| {
                Arc::new(EndpointEntry {
                    state: Mutex::new(EndpointState::Empty),
                    changed: Condvar::new(),
                    attempts: Mutex::new(EndpointAttemptTracker::default()),
                    active_acquires: AtomicUsize::new(0),
                })
            }));
            let lease = EndpointAcquireLease::new(Arc::clone(&entry));
            (entry, lease)
        };

        let deadline = Instant::now() + ACQUIRE_WAIT_TIMEOUT;
        let mut observed_attempt = entry
            .attempts
            .lock()
            .expect("network endpoint attempts poisoned")
            .active;
        let mut state = entry.state.lock().expect("network endpoint state poisoned");
        let observed_runtime_attempt = match &*state {
            EndpointState::Connecting(binding) | EndpointState::Ready(binding) => Some((
                binding.runtime.clone(),
                binding.runtime.connection_attempt_state(),
            )),
            EndpointState::Empty => None,
        };
        loop {
            {
                let attempts = entry
                    .attempts
                    .lock()
                    .expect("network endpoint attempts poisoned");
                if observed_attempt.is_none() {
                    observed_attempt = attempts.active;
                }
                if let Some(observed) = observed_attempt {
                    if attempts.observed_attempt_failed(observed) {
                        return Err(NetworkClientError::SessionUnavailable);
                    }
                }
            }
            if let Some((runtime, (attempt, active))) = &observed_runtime_attempt
                && let Some(error) = runtime.connection_attempt_failure_after(*attempt, *active)
            {
                return Err(error);
            }
            match &*state {
                EndpointState::Empty => {
                    // 新连接从 generation 1 起步；之后唯一推进者是 runtime
                    // 内部的重连协调器，endpoint 不再单独维护计数器。
                    let generation = ConnectionGeneration::new(1);
                    let connection = GatewayConnection::new(server_url.clone());
                    let runtime = GatewayRuntime::new_with_generation(
                        Arc::clone(&connection),
                        generation.get(),
                    );
                    self.install_runtime_handlers(&key, &entry, &runtime);
                    let binding = EndpointBinding { runtime };
                    entry
                        .attempts
                        .lock()
                        .expect("network endpoint attempts poisoned")
                        .begin(generation.get());
                    *state = EndpointState::Connecting(binding.clone());
                    self.mark_connecting(&key, generation, one_shot);
                    drop(state);
                    setup(&binding.runtime);
                    let result = connection.connect();
                    let mut current = entry.state.lock().expect("network endpoint state poisoned");
                    match result {
                        Ok(()) => {
                            entry
                                .attempts
                                .lock()
                                .expect("network endpoint attempts poisoned")
                                .complete(generation.get(), true);
                            if self.is_closing() {
                                *current = EndpointState::Empty;
                                entry.changed.notify_all();
                                drop(current);
                                let _ = connection.close();
                                return Err(NetworkClientError::SessionUnavailable);
                            }
                            *current = EndpointState::Ready(binding.clone());
                            entry.changed.notify_all();
                            self.mark_online(&key, generation);
                            return Ok(AcquiredEndpoint {
                                connection,
                                runtime: binding.runtime,
                                generation,
                                _lease: lease,
                            });
                        }
                        Err(error) => {
                            entry
                                .attempts
                                .lock()
                                .expect("network endpoint attempts poisoned")
                                .complete(generation.get(), false);
                            *current = EndpointState::Empty;
                            entry.changed.notify_all();
                            self.mark_connect_failed(&key, generation);
                            return Err(error);
                        }
                    }
                }
                EndpointState::Ready(binding) => {
                    if let Some(connection) = binding.runtime.connection() {
                        let generation =
                            ConnectionGeneration::new(binding.runtime.current_generation());
                        return Ok(AcquiredEndpoint {
                            connection,
                            runtime: binding.runtime.clone(),
                            generation,
                            _lease: lease,
                        });
                    }
                    if binding.runtime.is_recovering()
                        || binding.runtime.has_auto_reconnect_sessions()
                    {
                        let remaining = deadline.saturating_duration_since(Instant::now());
                        if remaining.is_zero() {
                            return Err(NetworkClientError::SessionUnavailable);
                        }
                        let (next, result) = entry
                            .changed
                            .wait_timeout(state, remaining)
                            .expect("network endpoint state poisoned");
                        if result.timed_out() {
                            return Err(NetworkClientError::SessionUnavailable);
                        }
                        state = next;
                        continue;
                    }

                    let old_runtime = binding.runtime.clone();
                    // 替换 runtime 时从旧 runtime 当前代 +1 派生，保证新连接不会
                    // 复用旧 runtime 可能仍在派发的 generation，stale 事件可被过滤。
                    let generation = ConnectionGeneration::new(
                        old_runtime.current_generation().saturating_add(1),
                    );
                    let connection = GatewayConnection::new(server_url.clone());
                    let runtime = GatewayRuntime::new_with_generation(
                        Arc::clone(&connection),
                        generation.get(),
                    );
                    self.install_runtime_handlers(&key, &entry, &runtime);
                    let replacement = EndpointBinding { runtime };
                    entry
                        .attempts
                        .lock()
                        .expect("network endpoint attempts poisoned")
                        .begin(generation.get());
                    *state = EndpointState::Connecting(replacement.clone());
                    self.mark_connecting(&key, generation, one_shot);
                    drop(state);
                    old_runtime.close();
                    setup(&replacement.runtime);
                    let result = connection.connect();
                    let mut current = entry.state.lock().expect("network endpoint state poisoned");
                    match result {
                        Ok(()) => {
                            entry
                                .attempts
                                .lock()
                                .expect("network endpoint attempts poisoned")
                                .complete(generation.get(), true);
                            if self.is_closing() {
                                *current = EndpointState::Empty;
                                entry.changed.notify_all();
                                drop(current);
                                let _ = connection.close();
                                return Err(NetworkClientError::SessionUnavailable);
                            }
                            *current = EndpointState::Ready(replacement.clone());
                            entry.changed.notify_all();
                            self.mark_online(&key, generation);
                            return Ok(AcquiredEndpoint {
                                connection,
                                runtime: replacement.runtime,
                                generation,
                                _lease: lease,
                            });
                        }
                        Err(error) => {
                            entry
                                .attempts
                                .lock()
                                .expect("network endpoint attempts poisoned")
                                .complete(generation.get(), false);
                            *current = EndpointState::Empty;
                            entry.changed.notify_all();
                            self.mark_connect_failed(&key, generation);
                            return Err(error);
                        }
                    }
                }
                EndpointState::Connecting(_) => {
                    let remaining = deadline.saturating_duration_since(Instant::now());
                    if remaining.is_zero() {
                        return Err(NetworkClientError::SessionUnavailable);
                    }
                    let (next, result) = entry
                        .changed
                        .wait_timeout(state, remaining)
                        .expect("network endpoint state poisoned");
                    if result.timed_out() {
                        return Err(NetworkClientError::SessionUnavailable);
                    }
                    state = next;
                }
            }
        }
    }

    pub fn ensure_session_ready(
        &self,
        logical_id: LogicalSessionId,
    ) -> Result<(), NetworkClientError> {
        let session = self
            .inner
            .sessions
            .lock()
            .expect("network runtime sessions poisoned")
            .get(&logical_id)
            .map(|record| record.session.clone())
            .ok_or(NetworkClientError::SessionUnavailable)?;
        session.ensure_currently_usable(SESSION_READY_WAIT_TIMEOUT)?;

        let matrix = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned");
        let current = matrix
            .session(logical_id)
            .ok_or(NetworkClientError::SessionUnavailable)?;
        let generation = match current.phase {
            SessionPhase::Ready(generation) => generation,
            _ => return Err(NetworkClientError::SessionUnavailable),
        };
        if !current
            .binding
            .is_some_and(|binding| binding.generation == generation)
            || !matrix
                .endpoint(&current.endpoint)
                .is_some_and(|endpoint| endpoint.phase == EndpointPhase::Online(generation))
        {
            return Err(NetworkClientError::SessionUnavailable);
        }
        Ok(())
    }

    pub(super) fn reserve_session(
        &self,
        logical_id: LogicalSessionId,
        endpoint: EndpointKey,
    ) -> Result<(), NetworkClientError> {
        let closing = self
            .inner
            .closing
            .lock()
            .expect("network runtime closing poisoned");
        if *closing {
            return Err(NetworkClientError::SessionUnavailable);
        }
        let sessions = self
            .inner
            .sessions
            .lock()
            .expect("network runtime sessions poisoned");
        let mut pending = self
            .inner
            .pending_sessions
            .lock()
            .expect("network runtime pending sessions poisoned");
        if sessions.contains_key(&logical_id) || pending.contains_key(&logical_id) {
            return Err(NetworkClientError::InvalidState("logical_session"));
        }
        pending.insert(logical_id, endpoint);
        drop(closing);
        Ok(())
    }

    pub(super) fn release_pending_session(&self, logical_id: LogicalSessionId) {
        self.inner
            .pending_sessions
            .lock()
            .expect("network runtime pending sessions poisoned")
            .remove(&logical_id);
    }
}

pub(super) fn is_current_connection(
    runtime: &GatewayRuntime,
    connection: &Arc<GatewayConnection>,
) -> bool {
    runtime
        .connection()
        .is_some_and(|current| Arc::ptr_eq(&current, connection))
}

pub(super) fn close_open_session(connection: &Arc<GatewayConnection>, session_id: u64) {
    if connection.is_session_active(session_id) {
        let _ = connection.send_session_close_notice_and_wait(SessionCloseNotice {
            session_id,
            reason_code: SESSION_CLOSE_REASON_NORMAL_CLOSE,
        });
        connection.discard_session(session_id);
    }
}
