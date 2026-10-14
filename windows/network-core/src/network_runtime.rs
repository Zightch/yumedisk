use std::collections::BTreeMap;
use std::fmt;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::time::Duration;
use std::time::Instant;

use crate::connection_authenticator::AuthCredentials;
use crate::disk_session::DiskSession;
use crate::error::NetworkClientError;
use crate::gateway_connection::GatewayConnection;
use crate::matrix_runtime::ConnectionAttemptId;
use crate::matrix_runtime::ConnectionGeneration;
use crate::matrix_runtime::EndpointKey;
use crate::matrix_runtime::EndpointPhase;
use crate::matrix_runtime::LogicalSessionId;
use crate::matrix_runtime::MatrixEvent;
use crate::matrix_runtime::MatrixRuntime;
use crate::matrix_runtime::ReconnectPolicy;
use crate::matrix_runtime::SessionPhase;
use crate::protocol_client::SESSION_CLOSE_REASON_GATEWAY_SHUTDOWN;
use crate::protocol_client::SESSION_CLOSE_REASON_NORMAL_CLOSE;
use crate::protocol_client::SESSION_CLOSE_REASON_ROUTE_LOST;
use crate::protocol_client::SessionCloseNotice;
use crate::protocol_client::SessionDataChangedNotice;
use crate::reconnectable_session::GatewayRuntime;
use crate::runtime_config::NetworkRuntimeConfigHandle;
use crate::server_url::ServerUrl;
use crate::session_describer::SessionDescriber;
use crate::session_describer::SessionMetadata;
use crate::session_opener::SessionOpener;

const ACQUIRE_WAIT_TIMEOUT: Duration = Duration::from_secs(5);
const SESSION_READY_WAIT_TIMEOUT: Duration = Duration::from_secs(5);

#[derive(Debug, Clone)]
pub struct NetworkSessionRequest {
    pub logical_session_id: LogicalSessionId,
    pub server_url: ServerUrl,
    pub credentials: AuthCredentials,
    pub reconnect: ReconnectPolicy,
    pub runtime_config: NetworkRuntimeConfigHandle,
}

#[derive(Debug, Clone)]
pub struct OpenedNetworkSession {
    pub logical_session_id: LogicalSessionId,
    pub endpoint: EndpointKey,
    pub disk_id: String,
    pub metadata: SessionMetadata,
    pub session: DiskSession,
}

#[derive(Debug, Clone)]
pub enum NetworkRuntimeEvent {
    SessionTerminal {
        logical_session_id: LogicalSessionId,
        error: NetworkClientError,
    },
    SessionDataChanged {
        logical_session_id: LogicalSessionId,
    },
}

type NetworkRuntimeEventHandler = Arc<dyn Fn(NetworkRuntimeEvent) + Send + Sync>;

#[derive(Clone)]
pub struct NetworkRuntime {
    inner: Arc<NetworkRuntimeInner>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct MatrixDiagnosticSnapshot {
    pub endpoints: Vec<crate::matrix_runtime::EndpointState>,
    pub sessions: Vec<crate::matrix_runtime::LogicalSessionState>,
}

impl fmt::Debug for NetworkRuntime {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        let (endpoint_count, connected_count) = self.connection_counts();
        formatter
            .debug_struct("NetworkRuntime")
            .field("endpoint_count", &endpoint_count)
            .field("connected_count", &connected_count)
            .finish()
    }
}

struct NetworkRuntimeInner {
    endpoints: Mutex<BTreeMap<EndpointKey, Arc<EndpointEntry>>>,
    matrix: Mutex<MatrixRuntime>,
    sessions: Mutex<BTreeMap<LogicalSessionId, LogicalSessionRecord>>,
    pending_sessions: Mutex<BTreeMap<LogicalSessionId, EndpointKey>>,
    event_handler: Mutex<Option<NetworkRuntimeEventHandler>>,
    closing: Mutex<bool>,
}

struct LogicalSessionRecord {
    endpoint: EndpointKey,
    session: DiskSession,
}

struct EndpointEntry {
    state: Mutex<EndpointState>,
    changed: Condvar,
    next_generation: Mutex<u64>,
    attempts: Mutex<EndpointAttemptTracker>,
    active_acquires: AtomicUsize,
}

#[derive(Default)]
struct EndpointAttemptTracker {
    next_sequence: u64,
    active: Option<u64>,
    active_generation: Option<u64>,
    last_failed: Option<u64>,
}

impl EndpointAttemptTracker {
    fn begin(&mut self, generation: u64) -> u64 {
        self.next_sequence = self.next_sequence.saturating_add(1);
        let sequence = self.next_sequence;
        self.active = Some(sequence);
        self.active_generation = Some(generation);
        sequence
    }

    fn complete(&mut self, generation: u64, succeeded: bool) {
        if self.active_generation != Some(generation) {
            return;
        }
        let Some(sequence) = self.active.take() else {
            return;
        };
        self.active_generation = None;
        if !succeeded {
            self.last_failed = Some(sequence);
        }
    }

    fn observed_attempt_failed(&self, observed: u64) -> bool {
        self.last_failed.is_some_and(|failed| failed >= observed)
    }
}

enum EndpointState {
    Empty,
    Connecting(EndpointBinding),
    Ready(EndpointBinding),
}

#[derive(Clone)]
struct EndpointBinding {
    runtime: GatewayRuntime,
}

pub struct AcquiredEndpoint {
    pub connection: Arc<GatewayConnection>,
    pub runtime: GatewayRuntime,
    pub generation: ConnectionGeneration,
    _lease: EndpointAcquireLease,
}

struct EndpointAcquireLease {
    entry: Arc<EndpointEntry>,
}

impl EndpointAcquireLease {
    fn new(entry: Arc<EndpointEntry>) -> Self {
        entry.active_acquires.fetch_add(1, Ordering::AcqRel);
        Self { entry }
    }
}

impl Drop for EndpointAcquireLease {
    fn drop(&mut self) {
        self.entry.active_acquires.fetch_sub(1, Ordering::AcqRel);
        self.entry.changed.notify_all();
    }
}

impl NetworkRuntime {
    pub fn new() -> Self {
        Self {
            inner: Arc::new(NetworkRuntimeInner {
                endpoints: Mutex::new(BTreeMap::new()),
                matrix: Mutex::new(MatrixRuntime::default()),
                sessions: Mutex::new(BTreeMap::new()),
                pending_sessions: Mutex::new(BTreeMap::new()),
                event_handler: Mutex::new(None),
                closing: Mutex::new(false),
            }),
        }
    }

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

    pub fn set_event_handler(&self, handler: Option<NetworkRuntimeEventHandler>) {
        *self
            .inner
            .event_handler
            .lock()
            .expect("network runtime event handler poisoned") = handler;
    }

    pub fn open_session_with_setup(
        &self,
        request: NetworkSessionRequest,
        setup: impl FnOnce(&GatewayRuntime),
    ) -> Result<OpenedNetworkSession, NetworkClientError> {
        self.open_session_with_setup_and_phase(request, setup, false)
    }

    fn open_session_with_setup_and_phase(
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
            let session_id = SessionOpener::new(Arc::clone(&acquired.connection)).open(&grant)?;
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

    fn acquire_with_setup_and_phase(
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
                    next_generation: Mutex::new(0),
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
                    let generation = allocate_generation(&entry);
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
                    let generation = allocate_generation(&entry);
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

    pub fn runtime(&self, server_url: &str) -> Option<GatewayRuntime> {
        let key = EndpointKey::from_canonical(server_url.to_owned());
        let endpoints = self
            .inner
            .endpoints
            .lock()
            .expect("network runtime endpoints poisoned");
        let entry = endpoints.get(&key)?;
        let state = entry.state.lock().expect("network endpoint state poisoned");
        match &*state {
            EndpointState::Empty => None,
            EndpointState::Connecting(binding) | EndpointState::Ready(binding) => {
                Some(binding.runtime.clone())
            }
        }
    }

    pub fn runtime_for_connection(
        &self,
        server_url: &str,
        connection: &Arc<GatewayConnection>,
    ) -> Option<GatewayRuntime> {
        self.runtime(server_url).filter(|runtime| {
            runtime
                .connection()
                .is_some_and(|current| Arc::ptr_eq(&current, connection))
        })
    }

    pub fn connection_counts(&self) -> (usize, usize) {
        let endpoints = self
            .inner
            .endpoints
            .lock()
            .expect("network runtime endpoints poisoned");
        let connected = endpoints
            .values()
            .filter(|entry| {
                let state = entry.state.lock().expect("network endpoint state poisoned");
                match &*state {
                    EndpointState::Empty => false,
                    EndpointState::Connecting(binding) | EndpointState::Ready(binding) => {
                        binding.runtime.connection().is_some()
                    }
                }
            })
            .count();
        (endpoints.len(), connected)
    }

    pub fn unregister_session(&self, logical_id: LogicalSessionId) {
        let record = self
            .inner
            .sessions
            .lock()
            .expect("network runtime sessions poisoned")
            .remove(&logical_id);
        let endpoint = record.as_ref().map(|record| record.endpoint.clone());
        if let Some(record) = record {
            let _ = record.session.close();
        }
        self.remove_matrix_session(logical_id);
        if let Some(endpoint) = endpoint {
            let has_sessions = self
                .inner
                .sessions
                .lock()
                .expect("network runtime sessions poisoned")
                .values()
                .any(|record| record.endpoint == endpoint);
            if !has_sessions {
                self.release_endpoint_if_idle(&endpoint);
            }
        }
    }

    pub fn release_endpoint_if_idle(&self, endpoint: &EndpointKey) -> bool {
        let removed = {
            let sessions = self
                .inner
                .sessions
                .lock()
                .expect("network runtime sessions poisoned");
            let pending = self
                .inner
                .pending_sessions
                .lock()
                .expect("network runtime pending sessions poisoned");
            if sessions.values().any(|record| record.endpoint == *endpoint)
                || pending.values().any(|candidate| candidate == endpoint)
            {
                return false;
            }
            let mut endpoints = self
                .inner
                .endpoints
                .lock()
                .expect("network runtime endpoints poisoned");
            if endpoints
                .get(endpoint)
                .is_some_and(|entry| entry.active_acquires.load(Ordering::Acquire) != 0)
            {
                return false;
            }
            endpoints.remove(endpoint)
        };

        let Some(entry) = removed else {
            self.inner
                .matrix
                .lock()
                .expect("network runtime matrix poisoned")
                .remove_endpoint_if_idle(endpoint);
            return false;
        };

        let runtime = {
            let state = entry.state.lock().expect("network endpoint state poisoned");
            match &*state {
                EndpointState::Empty => None,
                EndpointState::Connecting(binding) | EndpointState::Ready(binding) => {
                    Some(binding.runtime.clone())
                }
            }
        };
        if let Some(runtime) = runtime {
            runtime.close();
        }
        entry.changed.notify_all();
        self.inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned")
            .remove_endpoint_if_idle(endpoint);
        true
    }

    pub fn close_all(&self) {
        let sessions = {
            let mut closing = self
                .inner
                .closing
                .lock()
                .expect("network runtime closing poisoned");
            *closing = true;
            let sessions = std::mem::take(
                &mut *self
                    .inner
                    .sessions
                    .lock()
                    .expect("network runtime sessions poisoned"),
            );
            self.inner
                .pending_sessions
                .lock()
                .expect("network runtime pending sessions poisoned")
                .clear();
            sessions
        };
        for (logical_id, record) in sessions {
            let _ = record.session.close();
            self.remove_matrix_session(logical_id);
        }

        let endpoints = std::mem::take(
            &mut *self
                .inner
                .endpoints
                .lock()
                .expect("network runtime endpoints poisoned"),
        )
        .into_values()
        .collect::<Vec<_>>();
        for entry in endpoints {
            let state = entry.state.lock().expect("network endpoint state poisoned");
            let runtime = match &*state {
                EndpointState::Empty => continue,
                EndpointState::Connecting(binding) | EndpointState::Ready(binding) => {
                    binding.runtime.clone()
                }
            };
            runtime.close();
            entry.changed.notify_all();
        }
        *self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned") = MatrixRuntime::default();
        self.set_event_handler(None);
    }

    pub fn session_snapshot(
        &self,
        logical_id: LogicalSessionId,
    ) -> Option<crate::matrix_runtime::LogicalSessionState> {
        self.inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned")
            .session(logical_id)
            .cloned()
    }

    pub fn matrix_diagnostic_snapshot(&self) -> MatrixDiagnosticSnapshot {
        let matrix = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned");
        MatrixDiagnosticSnapshot {
            endpoints: matrix.endpoint_states(),
            sessions: matrix.session_states(),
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

    pub fn endpoint_snapshot(
        &self,
        endpoint: &EndpointKey,
    ) -> Option<crate::matrix_runtime::EndpointState> {
        self.inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned")
            .endpoint(endpoint)
            .cloned()
    }

    pub fn mark_online(&self, endpoint: &EndpointKey, generation: ConnectionGeneration) {
        if self.is_closing() {
            return;
        }
        let mut matrix = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned");
        matrix.ensure_endpoint(endpoint.clone());
        let _ = matrix.apply(MatrixEvent::ConnectionOnline {
            endpoint: endpoint.clone(),
            generation,
        });
    }

    fn mark_connecting(
        &self,
        endpoint: &EndpointKey,
        generation: ConnectionGeneration,
        one_shot: bool,
    ) {
        if self.is_closing() {
            return;
        }
        let mut matrix = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned");
        matrix.ensure_endpoint(endpoint.clone());
        let attempt = ConnectionAttemptId::new(generation.get());
        matrix.set_endpoint_phase(
            endpoint,
            if one_shot {
                EndpointPhase::OneShotReconnecting(attempt)
            } else {
                EndpointPhase::Connecting(attempt)
            },
        );
    }

    fn mark_connect_failed(&self, endpoint: &EndpointKey, generation: ConnectionGeneration) {
        if self.is_closing() {
            return;
        }
        let mut matrix = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned");
        let attempt = ConnectionAttemptId::new(generation.get());
        if matrix.endpoint(endpoint).is_some_and(|state| {
            matches!(
                state.phase,
                EndpointPhase::Connecting(current)
                    | EndpointPhase::OneShotReconnecting(current)
                    if current == attempt
            )
        }) {
            matrix.set_endpoint_phase(endpoint, EndpointPhase::Offline);
        }
    }

    fn mark_offline(&self, endpoint: &EndpointKey, generation: ConnectionGeneration) {
        if self.is_closing() {
            return;
        }
        let _ = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned")
            .apply(MatrixEvent::ConnectionOffline {
                endpoint: endpoint.clone(),
                generation,
            });
    }

    fn mark_recovering(
        &self,
        endpoint: &EndpointKey,
        generation: ConnectionGeneration,
        attempt: u64,
    ) {
        if self.is_closing() {
            return;
        }
        let _ = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned")
            .apply(MatrixEvent::ConnectionRecovering {
                endpoint: endpoint.clone(),
                generation,
                attempt: ConnectionAttemptId::new(attempt),
            });
    }

    fn mark_binding_ready(
        &self,
        logical_id: LogicalSessionId,
        generation: ConnectionGeneration,
        session_id: u64,
    ) {
        if self.is_closing() {
            return;
        }
        let mut matrix = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned");
        let Some(revision) = matrix.session(logical_id).map(|state| state.revision) else {
            return;
        };
        let _ = matrix.apply(MatrixEvent::SessionBindingReady {
            session: logical_id,
            revision,
            generation,
            wire_session_id: session_id,
        });
    }

    fn mark_session_terminal(&self, logical_id: LogicalSessionId, error: NetworkClientError) {
        if self.is_closing() {
            return;
        }
        let mut matrix = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned");
        let Some(revision) = matrix.session(logical_id).map(|state| state.revision) else {
            return;
        };
        let _ = matrix.apply(MatrixEvent::SessionTerminal {
            session: logical_id,
            revision,
        });
        drop(matrix);
        self.emit_event(NetworkRuntimeEvent::SessionTerminal {
            logical_session_id: logical_id,
            error,
        });
    }

    fn mark_binding_lost(&self, logical_id: LogicalSessionId, generation: ConnectionGeneration) {
        if self.is_closing() {
            return;
        }
        let mut matrix = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned");
        let Some(revision) = matrix.session(logical_id).map(|state| state.revision) else {
            return;
        };
        let _ = matrix.apply(MatrixEvent::SessionBindingLost {
            session: logical_id,
            revision,
            generation,
        });
    }

    fn handle_session_notice(
        &self,
        endpoint: &EndpointKey,
        generation: ConnectionGeneration,
        notice: SessionCloseNotice,
    ) {
        if self.is_closing() {
            return;
        }
        let logical_id = {
            self.inner
                .matrix
                .lock()
                .expect("network runtime matrix poisoned")
                .logical_session_for_binding(endpoint, generation, notice.session_id)
        };
        let Some(logical_id) = logical_id else {
            return;
        };

        let session = self
            .inner
            .sessions
            .lock()
            .expect("network runtime sessions poisoned")
            .get(&logical_id)
            .map(|record| record.session.clone());
        let Some(session) = session else {
            return;
        };
        match notice.reason_code {
            SESSION_CLOSE_REASON_ROUTE_LOST => {
                self.mark_binding_lost(logical_id, generation);
                if !session.request_session_restore(generation.get()) {
                    session.mark_terminal(NetworkClientError::SessionUnavailable);
                }
            }
            SESSION_CLOSE_REASON_GATEWAY_SHUTDOWN => session.request_reconnect(),
            _ => session.mark_terminal(NetworkClientError::SessionUnavailable),
        }
    }

    fn handle_session_data_changed(
        &self,
        endpoint: &EndpointKey,
        generation: ConnectionGeneration,
        notice: SessionDataChangedNotice,
    ) {
        if self.is_closing() {
            return;
        }
        let logical_id = {
            self.inner
                .matrix
                .lock()
                .expect("network runtime matrix poisoned")
                .logical_session_for_binding(endpoint, generation, notice.session_id)
        };
        if let Some(logical_session_id) = logical_id {
            self.emit_event(NetworkRuntimeEvent::SessionDataChanged { logical_session_id });
        }
    }

    fn emit_event(&self, event: NetworkRuntimeEvent) {
        let handler = self
            .inner
            .event_handler
            .lock()
            .expect("network runtime event handler poisoned")
            .clone();
        if let Some(handler) = handler {
            handler(event);
        }
    }

    fn bind_matrix_session(
        &self,
        logical_id: LogicalSessionId,
        generation: ConnectionGeneration,
        session_id: u64,
    ) -> Result<(), NetworkClientError> {
        let mut matrix = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned");
        let revision = matrix
            .session(logical_id)
            .map(|state| state.revision)
            .ok_or(NetworkClientError::SessionUnavailable)?;
        matrix
            .apply(MatrixEvent::SessionBindingReady {
                session: logical_id,
                revision,
                generation,
                wire_session_id: session_id,
            })
            .map_err(|_| NetworkClientError::SessionUnavailable)
    }

    fn register_matrix_session(
        &self,
        logical_id: LogicalSessionId,
        endpoint: &EndpointKey,
        reconnect: ReconnectPolicy,
    ) -> Result<(), NetworkClientError> {
        self.inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned")
            .register_session(logical_id, endpoint.clone(), reconnect)
            .map(|_| ())
            .map_err(|_| NetworkClientError::InvalidState("logical_session"))
    }

    fn remove_matrix_session(&self, logical_id: LogicalSessionId) {
        let _ = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned")
            .remove_session(logical_id);
    }

    fn reserve_session(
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

    fn release_pending_session(&self, logical_id: LogicalSessionId) {
        self.inner
            .pending_sessions
            .lock()
            .expect("network runtime pending sessions poisoned")
            .remove(&logical_id);
    }

    fn is_closing(&self) -> bool {
        *self
            .inner
            .closing
            .lock()
            .expect("network runtime closing poisoned")
    }

    fn install_runtime_handlers(
        &self,
        endpoint: &EndpointKey,
        entry: &Arc<EndpointEntry>,
        runtime: &GatewayRuntime,
    ) {
        let weak_inner = Arc::downgrade(&self.inner);
        let endpoint_key = endpoint.clone();
        let entry_for_online = Arc::clone(entry);
        runtime.set_connection_online_handler(Some(Arc::new(move |generation| {
            entry_for_online
                .attempts
                .lock()
                .expect("network endpoint attempts poisoned")
                .complete(generation, true);
            if let Some(inner) = weak_inner.upgrade() {
                NetworkRuntime { inner }
                    .mark_online(&endpoint_key, ConnectionGeneration::new(generation));
            }
            entry_for_online.changed.notify_all();
        })));

        let weak_inner = Arc::downgrade(&self.inner);
        let endpoint_key = endpoint.clone();
        let entry_for_offline = Arc::clone(entry);
        runtime.set_connection_offline_handler(Some(Arc::new(move |generation| {
            entry_for_offline
                .attempts
                .lock()
                .expect("network endpoint attempts poisoned")
                .complete(generation, false);
            if let Some(inner) = weak_inner.upgrade() {
                NetworkRuntime { inner }
                    .mark_offline(&endpoint_key, ConnectionGeneration::new(generation));
            }
            entry_for_offline.changed.notify_all();
        })));

        let weak_inner = Arc::downgrade(&self.inner);
        let endpoint_key = endpoint.clone();
        let entry_for_recovering = Arc::clone(entry);
        runtime.set_connection_recovering_handler(Some(Arc::new(move |generation, attempt| {
            entry_for_recovering
                .attempts
                .lock()
                .expect("network endpoint attempts poisoned")
                .begin(generation);
            if let Some(inner) = weak_inner.upgrade() {
                NetworkRuntime { inner }.mark_recovering(
                    &endpoint_key,
                    ConnectionGeneration::new(generation),
                    attempt,
                );
            }
            entry_for_recovering.changed.notify_all();
        })));

        let weak_inner = Arc::downgrade(&self.inner);
        runtime.set_session_binding_handler(Some(Arc::new(
            move |logical_id, generation, session_id| {
                if let Some(inner) = weak_inner.upgrade() {
                    NetworkRuntime { inner }.mark_binding_ready(
                        LogicalSessionId::new(logical_id),
                        ConnectionGeneration::new(generation),
                        session_id,
                    );
                }
            },
        )));

        let weak_inner = Arc::downgrade(&self.inner);
        runtime.set_logical_session_terminal_handler(Some(Arc::new(move |logical_id, error| {
            if let Some(inner) = weak_inner.upgrade() {
                NetworkRuntime { inner }
                    .mark_session_terminal(LogicalSessionId::new(logical_id), error);
            }
        })));

        let weak_inner = Arc::downgrade(&self.inner);
        let endpoint_key = endpoint.clone();
        runtime.set_generation_session_notice_handler(Some(Arc::new(move |generation, notice| {
            if let Some(inner) = weak_inner.upgrade() {
                NetworkRuntime { inner }.handle_session_notice(
                    &endpoint_key,
                    ConnectionGeneration::new(generation),
                    notice,
                );
            }
        })));

        let weak_inner = Arc::downgrade(&self.inner);
        let endpoint_key = endpoint.clone();
        runtime.set_generation_session_data_changed_handler(Some(Arc::new(
            move |generation, notice| {
                if let Some(inner) = weak_inner.upgrade() {
                    NetworkRuntime { inner }.handle_session_data_changed(
                        &endpoint_key,
                        ConnectionGeneration::new(generation),
                        notice,
                    );
                }
            },
        )));
    }
}

fn allocate_generation(entry: &EndpointEntry) -> ConnectionGeneration {
    let mut next = entry
        .next_generation
        .lock()
        .expect("network endpoint generation poisoned");
    *next = next.saturating_add(1).max(1);
    ConnectionGeneration::new(*next)
}

fn is_current_connection(runtime: &GatewayRuntime, connection: &Arc<GatewayConnection>) -> bool {
    runtime
        .connection()
        .is_some_and(|current| Arc::ptr_eq(&current, connection))
}

fn close_open_session(connection: &Arc<GatewayConnection>, session_id: u64) {
    if connection.is_session_active(session_id) {
        let _ = connection.send_session_close_notice_and_wait(SessionCloseNotice {
            session_id,
            reason_code: SESSION_CLOSE_REASON_NORMAL_CLOSE,
        });
        connection.discard_session(session_id);
    }
}

impl Default for NetworkRuntime {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::hello_client::expect_client_hello;
    use crate::matrix_runtime::SessionPhase;
    use crate::protocol_client::ClientOperationCode;
    use crate::protocol_client::FLAG_RESPONSE;
    use crate::protocol_client::HEADER_SIZE;
    use crate::protocol_client::PROTOCOL_VERSION;
    use crate::protocol_client::ProtocolHeader;
    use crate::protocol_client::ProtocolStatusCode;
    use crate::protocol_client::parse_request_header;
    use crate::transport_client::MAX_FRAME_PAYLOAD_BYTES;
    use crate::transport_client::read_frame_into;
    use crate::transport_client::write_frame;
    use std::net::TcpListener;
    use std::sync::atomic::AtomicUsize;
    use std::sync::atomic::Ordering;
    use std::thread;

    const CLAIM_CODE: &str =
        "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";

    fn response(
        operation: ClientOperationCode,
        request_id: u64,
        session_id: u64,
        body: &[u8],
    ) -> Vec<u8> {
        ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: operation,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id,
            session_id,
        }
        .encode(body)
    }

    fn serve_initial_attach(mut stream: std::net::TcpStream) {
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        serve_attach(&mut stream, &mut buffer, 77);
        thread::sleep(Duration::from_millis(100));
    }

    fn serve_attach(stream: &mut std::net::TcpStream, buffer: &mut [u8], session_id: u64) {
        let auth_start = read_next_auth_start(stream, buffer);
        let auth_start_header = parse_request_header(&auth_start).expect("auth start should parse");
        assert_eq!(auth_start_header.op_code, ClientOperationCode::AuthStart);
        let mut auth_start_body = Vec::new();
        auth_start_body.push(1);
        auth_start_body.extend_from_slice(&16u16.to_be_bytes());
        auth_start_body.extend_from_slice(&[7u8; 16]);
        auth_start_body.extend_from_slice(&3u16.to_be_bytes());
        auth_start_body.extend_from_slice(b"tok");
        write_frame(
            &mut *stream,
            &response(
                ClientOperationCode::AuthStart,
                auth_start_header.request_id,
                0,
                &auth_start_body,
            ),
        )
        .expect("auth start response should arrive");

        let auth_finish = read_frame_into(&mut *stream, buffer)
            .expect("auth finish should arrive")
            .to_vec();
        let auth_finish_header =
            parse_request_header(&auth_finish).expect("auth finish should parse");
        assert_eq!(auth_finish_header.op_code, ClientOperationCode::AuthFinish);
        write_frame(
            &mut *stream,
            &response(
                ClientOperationCode::AuthFinish,
                auth_finish_header.request_id,
                0,
                &1u64.to_be_bytes(),
            ),
        )
        .expect("auth finish response should arrive");

        let session_open = read_frame_into(&mut *stream, buffer)
            .expect("session open should arrive")
            .to_vec();
        let session_open_header =
            parse_request_header(&session_open).expect("session open should parse");
        assert_eq!(
            session_open_header.op_code,
            ClientOperationCode::SessionOpen
        );
        write_frame(
            &mut *stream,
            &response(
                ClientOperationCode::SessionOpen,
                session_open_header.request_id,
                session_id,
                &[],
            ),
        )
        .expect("session open response should arrive");

        let describe = read_frame_into(&mut *stream, buffer)
            .expect("session describe should arrive")
            .to_vec();
        let describe_header = parse_request_header(&describe).expect("describe should parse");
        assert_eq!(
            describe_header.op_code,
            ClientOperationCode::SessionDescribe
        );
        let mut describe_body = Vec::new();
        describe_body.extend_from_slice(&4096u64.to_be_bytes());
        describe_body.extend_from_slice(&0u16.to_be_bytes());
        describe_body.extend_from_slice(&0u16.to_be_bytes());
        describe_body.extend_from_slice(&[9u8; 16]);
        write_frame(
            &mut *stream,
            &response(
                ClientOperationCode::SessionDescribe,
                describe_header.request_id,
                session_id,
                &describe_body,
            ),
        )
        .expect("describe response should arrive");
    }

    fn read_next_auth_start(stream: &mut std::net::TcpStream, buffer: &mut [u8]) -> Vec<u8> {
        loop {
            let request = read_frame_into(&mut *stream, buffer)
                .expect("control request should arrive")
                .to_vec();
            let header = parse_request_header(&request).expect("control request should parse");
            if header.op_code == ClientOperationCode::ConnHeartbeat {
                write_frame(
                    &mut *stream,
                    &response(
                        ClientOperationCode::ConnHeartbeat,
                        header.request_id,
                        0,
                        &[],
                    ),
                )
                .expect("heartbeat response should send");
                continue;
            }
            return request;
        }
    }

    #[test]
    fn open_session_runs_attach_in_core_and_publishes_matrix_binding() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        let server = thread::spawn(move || {
            let (stream, _) = listener.accept().expect("connection should be accepted");
            serve_initial_attach(stream);
        });

        let runtime = NetworkRuntime::new();
        let server_url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
        let opened = runtime
            .open_session(NetworkSessionRequest {
                logical_session_id: LogicalSessionId::new(11),
                server_url: server_url.clone(),
                credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                    .expect("claim code should parse"),
                reconnect: ReconnectPolicy::Disabled,
                runtime_config: NetworkRuntimeConfigHandle::default(),
            })
            .expect("core attach should succeed");

        assert_eq!(opened.disk_id, "A1b2C3d4E5f6G7h8");
        assert_eq!(opened.metadata.disk_size_bytes, 4096);
        let snapshot = runtime
            .session_snapshot(LogicalSessionId::new(11))
            .expect("logical session should be registered");
        assert_eq!(
            snapshot.phase,
            crate::matrix_runtime::SessionPhase::Ready(ConnectionGeneration::new(1))
        );
        assert_eq!(snapshot.binding.unwrap().wire_session_id, 77);

        runtime.close_all();
        server.join().expect("server should join");
    }

    #[test]
    fn auto_session_reconnect_updates_matrix_to_the_new_generation() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        let server = thread::spawn(move || {
            let (first, _) = listener
                .accept()
                .expect("first connection should be accepted");
            serve_initial_attach(first);
            let (second, _) = listener
                .accept()
                .expect("replacement connection should be accepted");
            serve_initial_attach(second);
        });

        let runtime = NetworkRuntime::new();
        let server_url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
        runtime
            .open_session(NetworkSessionRequest {
                logical_session_id: LogicalSessionId::new(12),
                server_url: server_url.clone(),
                credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                    .expect("claim code should parse"),
                reconnect: ReconnectPolicy::Auto,
                runtime_config: NetworkRuntimeConfigHandle::default(),
            })
            .expect("initial auto session should open");

        let mut recovered = false;
        for _ in 0..200 {
            if runtime
                .session_snapshot(LogicalSessionId::new(12))
                .is_some_and(|state| {
                    state.phase
                        == crate::matrix_runtime::SessionPhase::Ready(ConnectionGeneration::new(2))
                })
            {
                recovered = true;
                break;
            }
            thread::sleep(Duration::from_millis(10));
        }
        assert!(recovered, "logical session should bind to generation two");

        runtime.close_all();
        server.join().expect("server should join");
    }

    #[test]
    fn concurrent_acquire_uses_one_endpoint_connection() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        let accepted = Arc::new(AtomicUsize::new(0));
        let accepted_server = Arc::clone(&accepted);
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("connection should be accepted");
            accepted_server.fetch_add(1, Ordering::AcqRel);
            expect_client_hello(&mut stream);
            thread::sleep(Duration::from_millis(100));
        });

        let runtime = NetworkRuntime::new();
        let url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
        let first_runtime = runtime.clone();
        let first_url = url.clone();
        let first = thread::spawn(move || first_runtime.acquire_with_setup(&first_url, |_| {}));
        thread::sleep(Duration::from_millis(10));
        let second = runtime
            .acquire_with_setup(&url, |_| {})
            .expect("second acquire should wait for first");
        let first = first
            .join()
            .expect("first acquire should join")
            .expect("first acquire should succeed");
        assert!(Arc::ptr_eq(&first.connection, &second.connection));
        assert_eq!(accepted.load(Ordering::Acquire), 1);
        runtime.close_all();
        server.join().expect("server should join");
    }

    #[test]
    fn different_endpoints_connect_without_blocking_each_other() {
        let first_listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let first_address = first_listener.local_addr().expect("address should exist");
        let second_listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let second_address = second_listener.local_addr().expect("address should exist");
        let (first_seen_tx, first_seen_rx) = std::sync::mpsc::channel();
        let (first_release_tx, first_release_rx) = std::sync::mpsc::channel();
        let (second_seen_tx, second_seen_rx) = std::sync::mpsc::channel();
        let (second_release_tx, second_release_rx) = std::sync::mpsc::channel();

        let first_server = thread::spawn(move || {
            let (mut stream, _) = first_listener
                .accept()
                .expect("connection should be accepted");
            let mut hello = [0_u8; 12];
            std::io::Read::read_exact(&mut stream, &mut hello).expect("hello should arrive");
            first_seen_tx.send(()).expect("hello signal should send");
            first_release_rx
                .recv_timeout(Duration::from_secs(2))
                .expect("hello release should arrive");
            std::io::Write::write_all(
                &mut stream,
                &[b'Y', b'D', b'H', b'L', 1, 2, 0, 0, 0, 0, 0, 0],
            )
            .expect("hello response should send");
            let mut byte = [0_u8; 1];
            let _ = std::io::Read::read(&mut stream, &mut byte);
        });
        let second_server = thread::spawn(move || {
            let (mut stream, _) = second_listener
                .accept()
                .expect("connection should be accepted");
            let mut hello = [0_u8; 12];
            std::io::Read::read_exact(&mut stream, &mut hello).expect("hello should arrive");
            second_seen_tx.send(()).expect("hello signal should send");
            second_release_rx
                .recv_timeout(Duration::from_secs(2))
                .expect("hello release should arrive");
            std::io::Write::write_all(
                &mut stream,
                &[b'Y', b'D', b'H', b'L', 1, 2, 0, 0, 0, 0, 0, 0],
            )
            .expect("hello response should send");
            let mut byte = [0_u8; 1];
            let _ = std::io::Read::read(&mut stream, &mut byte);
        });

        let runtime = NetworkRuntime::new();
        let first_runtime = runtime.clone();
        let first_url =
            ServerUrl::parse(&format!("zydn://{first_address}")).expect("URL should parse");
        let first_acquire_url = first_url.clone();
        let first_acquire =
            thread::spawn(move || first_runtime.acquire_with_setup(&first_acquire_url, |_| {}));
        let second_runtime = runtime.clone();
        let second_url =
            ServerUrl::parse(&format!("zydn://{second_address}")).expect("URL should parse");
        let second_acquire_url = second_url.clone();
        let second_acquire =
            thread::spawn(move || second_runtime.acquire_with_setup(&second_acquire_url, |_| {}));

        first_seen_rx
            .recv_timeout(Duration::from_secs(1))
            .expect("first endpoint should start connecting");
        second_seen_rx
            .recv_timeout(Duration::from_secs(1))
            .expect("second endpoint should connect independently");
        first_release_tx.send(()).expect("release should send");
        second_release_tx.send(()).expect("release should send");
        let first_acquired = first_acquire
            .join()
            .expect("first acquire should join")
            .expect("first acquire should succeed");
        let second_acquired = second_acquire
            .join()
            .expect("second acquire should join")
            .expect("second acquire should succeed");

        assert!(!Arc::ptr_eq(
            &first_acquired.connection,
            &second_acquired.connection
        ));
        assert_eq!(runtime.connection_counts(), (2, 2));
        drop(first_acquired);
        drop(second_acquired);
        runtime.close_all();
        first_server.join().expect("server should join");
        second_server.join().expect("server should join");
    }

    #[test]
    fn endpoint_generation_allocator_is_monotonic() {
        let entry = Arc::new(EndpointEntry {
            state: Mutex::new(EndpointState::Empty),
            changed: Condvar::new(),
            next_generation: Mutex::new(0),
            attempts: Mutex::new(EndpointAttemptTracker::default()),
            active_acquires: AtomicUsize::new(0),
        });
        assert_eq!(allocate_generation(&entry).get(), 1);
        assert_eq!(allocate_generation(&entry).get(), 2);
    }

    #[test]
    fn endpoint_attempt_tracker_keeps_a_failed_round_distinct_from_its_successor() {
        let mut attempts = EndpointAttemptTracker::default();
        let first = attempts.begin(1);
        attempts.complete(1, false);
        let second = attempts.begin(2);

        assert_eq!(first, 1);
        assert_eq!(second, 2);
        assert_eq!(attempts.active, Some(second));
        assert_eq!(attempts.last_failed, Some(first));
        assert!(attempts.observed_attempt_failed(first));
        assert!(!attempts.observed_attempt_failed(second));
    }

    #[test]
    fn endpoint_attempt_tracker_does_not_fail_a_successful_round_when_next_round_starts() {
        let mut attempts = EndpointAttemptTracker::default();
        let first = attempts.begin(1);
        attempts.complete(1, true);
        let second = attempts.begin(2);

        assert!(!attempts.observed_attempt_failed(first));
        assert!(!attempts.observed_attempt_failed(second));
    }

    #[test]
    fn endpoint_attempt_tracker_ignores_late_callbacks_from_an_old_generation() {
        let mut attempts = EndpointAttemptTracker::default();
        let first = attempts.begin(1);
        let second = attempts.begin(2);

        attempts.complete(1, false);
        assert_eq!(attempts.active, Some(second));
        assert!(!attempts.observed_attempt_failed(second));

        attempts.complete(2, true);
        assert!(!attempts.observed_attempt_failed(first));
        assert!(!attempts.observed_attempt_failed(second));
    }

    #[test]
    fn matrix_session_is_removed_when_runtime_unregisters_it() {
        let runtime = NetworkRuntime::new();
        let id = LogicalSessionId::new(7);
        let endpoint = EndpointKey::from_canonical("zydn://example.test:9736".to_owned());
        runtime
            .inner
            .matrix
            .lock()
            .expect("matrix should not be poisoned")
            .register_session(id, endpoint, ReconnectPolicy::Auto)
            .expect("session should register");
        runtime.unregister_session(id);
        assert!(runtime.session_snapshot(id).is_none());
    }

    #[test]
    fn idle_endpoint_release_removes_transport_and_matrix_state() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("connection should be accepted");
            expect_client_hello(&mut stream);
            let mut byte = [0_u8; 1];
            let _ = std::io::Read::read(&mut stream, &mut byte);
        });

        let runtime = NetworkRuntime::new();
        let url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
        let endpoint = EndpointKey::new(&url);
        runtime
            .acquire_with_setup(&url, |_| {})
            .expect("endpoint should connect");

        assert_eq!(runtime.connection_counts(), (1, 1));
        assert!(runtime.endpoint_snapshot(&endpoint).is_some());
        assert!(runtime.release_endpoint_if_idle(&endpoint));
        assert_eq!(runtime.connection_counts(), (0, 0));
        assert!(runtime.endpoint_snapshot(&endpoint).is_none());

        server.join().expect("server should join");
    }

    #[test]
    fn active_endpoint_acquire_prevents_idle_release() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("connection should be accepted");
            expect_client_hello(&mut stream);
            let mut byte = [0_u8; 1];
            let _ = std::io::Read::read(&mut stream, &mut byte);
        });

        let runtime = NetworkRuntime::new();
        let url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
        let endpoint = EndpointKey::new(&url);
        let acquired = runtime
            .acquire_with_setup(&url, |_| {})
            .expect("endpoint should connect");

        assert!(!runtime.release_endpoint_if_idle(&endpoint));
        drop(acquired);
        assert!(runtime.release_endpoint_if_idle(&endpoint));

        server.join().expect("server should join");
    }

    #[test]
    fn removing_last_session_keeps_online_endpoint_for_transport_reuse() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener
            .local_addr()
            .expect("listener address should exist");
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("connection should be accepted");
            expect_client_hello(&mut stream);
            let mut byte = [0_u8; 1];
            let _ = std::io::Read::read(&mut stream, &mut byte);
        });

        let runtime = NetworkRuntime::new();
        let server_url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
        let endpoint = EndpointKey::new(&server_url);
        let acquired = runtime
            .acquire_with_setup(&server_url, |_| {})
            .expect("endpoint should connect");
        let generation = acquired.generation;

        runtime
            .register_matrix_session(LogicalSessionId::new(81), &endpoint, ReconnectPolicy::Auto)
            .expect("first matrix session should register");
        runtime.remove_matrix_session(LogicalSessionId::new(81));

        assert_eq!(
            runtime
                .endpoint_snapshot(&endpoint)
                .expect("endpoint should remain in the matrix")
                .phase,
            EndpointPhase::Online(generation)
        );

        runtime
            .register_matrix_session(LogicalSessionId::new(82), &endpoint, ReconnectPolicy::Auto)
            .expect("reused matrix session should register");
        runtime
            .bind_matrix_session(LogicalSessionId::new(82), generation, 9001)
            .expect("reused endpoint should accept the new session binding");

        runtime.remove_matrix_session(LogicalSessionId::new(82));
        drop(acquired);
        assert!(runtime.release_endpoint_if_idle(&endpoint));
        server.join().expect("server should join");
    }

    #[test]
    fn one_shot_open_exposes_one_shot_endpoint_phase() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        let (hello_sender, hello_receiver) = std::sync::mpsc::channel();
        let (release_sender, release_receiver) = std::sync::mpsc::channel();
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("connection should be accepted");
            let mut hello = [0_u8; 12];
            std::io::Read::read_exact(&mut stream, &mut hello).expect("hello should arrive");
            hello_sender.send(()).expect("hello signal should send");
            release_receiver
                .recv()
                .expect("release signal should arrive");
        });

        let runtime = NetworkRuntime::new();
        let open_runtime = runtime.clone();
        let server_url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
        let endpoint = EndpointKey::new(&server_url);
        let open = thread::spawn(move || {
            open_runtime.open_session_one_shot(NetworkSessionRequest {
                logical_session_id: LogicalSessionId::new(31),
                server_url,
                credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                    .expect("claim code should parse"),
                reconnect: ReconnectPolicy::Auto,
                runtime_config: NetworkRuntimeConfigHandle::default(),
            })
        });

        hello_receiver
            .recv_timeout(Duration::from_secs(1))
            .expect("connect should reach hello");
        assert!(matches!(
            runtime
                .endpoint_snapshot(&endpoint)
                .expect("endpoint should exist")
                .phase,
            EndpointPhase::OneShotReconnecting(_)
        ));

        release_sender.send(()).expect("release signal should send");
        assert!(open.join().expect("open thread should join").is_err());
        assert_eq!(runtime.connection_counts(), (0, 0));
        server.join().expect("server should join");
    }

    #[test]
    fn one_shot_open_reuses_an_online_auto_reconnect_endpoint() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        let accepted = Arc::new(AtomicUsize::new(0));
        let accepted_server = Arc::clone(&accepted);
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("connection should be accepted");
            accepted_server.fetch_add(1, Ordering::AcqRel);
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
            serve_attach(&mut stream, &mut buffer, 77);
            serve_attach(&mut stream, &mut buffer, 78);
            let mut sink = [0_u8; 256];
            while std::io::Read::read(&mut stream, &mut sink).unwrap_or(0) != 0 {}
        });

        let runtime = NetworkRuntime::new();
        let server_url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
        let first = runtime
            .open_session(NetworkSessionRequest {
                logical_session_id: LogicalSessionId::new(51),
                server_url: server_url.clone(),
                credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                    .expect("claim code should parse"),
                reconnect: ReconnectPolicy::Auto,
                runtime_config: NetworkRuntimeConfigHandle::default(),
            })
            .expect("initial session should open");
        let second = runtime
            .open_session_one_shot(NetworkSessionRequest {
                logical_session_id: LogicalSessionId::new(52),
                server_url: server_url.clone(),
                credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                    .expect("claim code should parse"),
                reconnect: ReconnectPolicy::Auto,
                runtime_config: NetworkRuntimeConfigHandle::default(),
            })
            .expect("one-shot session should reuse the endpoint");

        assert!(Arc::ptr_eq(
            first.session.connection(),
            second.session.connection()
        ));
        assert_eq!(accepted.load(Ordering::Acquire), 1);
        assert_eq!(runtime.connection_counts(), (1, 1));
        assert_eq!(
            runtime
                .endpoint_snapshot(&EndpointKey::new(&server_url))
                .expect("endpoint should exist")
                .phase,
            EndpointPhase::Online(ConnectionGeneration::new(1))
        );
        assert_eq!(
            runtime
                .session_snapshot(LogicalSessionId::new(52))
                .expect("one-shot session should exist")
                .reconnect,
            ReconnectPolicy::Disabled
        );
        runtime
            .ensure_session_ready(LogicalSessionId::new(51))
            .expect("auto session should be ready");
        runtime
            .ensure_session_ready(LogicalSessionId::new(52))
            .expect("one-shot session should be ready");

        runtime.close_all();
        server.join().expect("server should join");
    }

    #[test]
    fn one_shot_open_joins_an_auto_reconnect_attempt() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        let accepted = Arc::new(AtomicUsize::new(0));
        let accepted_server = Arc::clone(&accepted);
        let (replacement_hello_tx, replacement_hello_rx) = std::sync::mpsc::channel();
        let (replacement_release_tx, replacement_release_rx) = std::sync::mpsc::channel();
        let server = thread::spawn(move || {
            let (first, _) = listener
                .accept()
                .expect("first connection should be accepted");
            accepted_server.fetch_add(1, Ordering::AcqRel);
            serve_initial_attach(first);

            let (mut replacement, _) = listener
                .accept()
                .expect("replacement connection should be accepted");
            accepted_server.fetch_add(1, Ordering::AcqRel);
            let mut hello = [0_u8; 12];
            std::io::Read::read_exact(&mut replacement, &mut hello)
                .expect("replacement hello should arrive");
            replacement_hello_tx
                .send(())
                .expect("replacement hello signal should send");
            replacement_release_rx
                .recv_timeout(Duration::from_secs(2))
                .expect("replacement release should arrive");
            std::io::Write::write_all(
                &mut replacement,
                &[b'Y', b'D', b'H', b'L', 1, 2, 0, 0, 0, 0, 0, 0],
            )
            .expect("replacement hello response should send");
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
            serve_attach(&mut replacement, &mut buffer, 88);
            serve_attach(&mut replacement, &mut buffer, 89);
            let mut sink = [0_u8; 256];
            while std::io::Read::read(&mut replacement, &mut sink).unwrap_or(0) != 0 {}
        });

        let runtime = NetworkRuntime::new();
        let server_url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
        runtime
            .open_session(NetworkSessionRequest {
                logical_session_id: LogicalSessionId::new(61),
                server_url: server_url.clone(),
                credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                    .expect("claim code should parse"),
                reconnect: ReconnectPolicy::Auto,
                runtime_config: NetworkRuntimeConfigHandle::default(),
            })
            .expect("initial session should open");
        replacement_hello_rx
            .recv_timeout(Duration::from_secs(3))
            .expect("replacement should start");
        assert!(matches!(
            runtime
                .endpoint_snapshot(&EndpointKey::new(&server_url))
                .expect("endpoint should exist")
                .phase,
            EndpointPhase::AutoReconnecting(_)
        ));

        let one_shot_runtime = runtime.clone();
        let one_shot_url = server_url.clone();
        let one_shot = thread::spawn(move || {
            one_shot_runtime.open_session_one_shot(NetworkSessionRequest {
                logical_session_id: LogicalSessionId::new(62),
                server_url: one_shot_url,
                credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                    .expect("claim code should parse"),
                reconnect: ReconnectPolicy::Auto,
                runtime_config: NetworkRuntimeConfigHandle::default(),
            })
        });
        thread::sleep(Duration::from_millis(20));
        assert_eq!(accepted.load(Ordering::Acquire), 2);
        replacement_release_tx
            .send(())
            .expect("replacement release should send");
        one_shot
            .join()
            .expect("one-shot open should join")
            .expect("one-shot open should reuse the replacement");

        for logical_id in [61, 62] {
            assert_eq!(
                runtime
                    .session_snapshot(LogicalSessionId::new(logical_id))
                    .expect("session should exist")
                    .phase,
                crate::matrix_runtime::SessionPhase::Ready(ConnectionGeneration::new(2))
            );
        }
        assert_eq!(accepted.load(Ordering::Acquire), 2);
        assert_eq!(runtime.connection_counts(), (1, 1));

        runtime.close_all();
        server.join().expect("server should join");
    }

    #[test]
    fn route_lost_restores_only_the_affected_session_on_the_live_connection() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        let accepted = Arc::new(AtomicUsize::new(0));
        let accepted_server = Arc::clone(&accepted);
        let (send_notice, receive_notice) = std::sync::mpsc::channel();
        let (notice_sent, wait_notice_sent) = std::sync::mpsc::channel();
        let (allow_restore, wait_allow_restore) = std::sync::mpsc::channel();
        let (restored, wait_restored) = std::sync::mpsc::channel();
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("connection should be accepted");
            accepted_server.fetch_add(1, Ordering::AcqRel);
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
            serve_attach(&mut stream, &mut buffer, 71);
            serve_attach(&mut stream, &mut buffer, 72);

            receive_notice
                .recv_timeout(Duration::from_secs(2))
                .expect("route loss should be requested");
            write_frame(
                &mut stream,
                &SessionCloseNotice {
                    session_id: 72,
                    reason_code: SESSION_CLOSE_REASON_ROUTE_LOST,
                }
                .encode_notice()
                .expect("route loss notice should encode"),
            )
            .expect("route loss notice should send");
            notice_sent.send(()).expect("notice signal should send");

            wait_allow_restore
                .recv_timeout(Duration::from_secs(2))
                .expect("session restore should be released");
            serve_attach(&mut stream, &mut buffer, 73);
            restored.send(()).expect("restore signal should send");

            let mut sink = [0_u8; 256];
            while std::io::Read::read(&mut stream, &mut sink).unwrap_or(0) != 0 {}
        });

        let runtime = NetworkRuntime::new();
        let server_url =
            ServerUrl::parse(&format!("zydn://{address}")).expect("server URL should parse");
        let first = runtime
            .open_session(NetworkSessionRequest {
                logical_session_id: LogicalSessionId::new(71),
                server_url: server_url.clone(),
                credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                    .expect("claim code should parse"),
                reconnect: ReconnectPolicy::Auto,
                runtime_config: NetworkRuntimeConfigHandle::default(),
            })
            .expect("first session should open");
        let second = runtime
            .open_session(NetworkSessionRequest {
                logical_session_id: LogicalSessionId::new(72),
                server_url: server_url.clone(),
                credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                    .expect("claim code should parse"),
                reconnect: ReconnectPolicy::Auto,
                runtime_config: NetworkRuntimeConfigHandle::default(),
            })
            .expect("second session should open");
        assert!(Arc::ptr_eq(
            first.session.connection(),
            second.session.connection()
        ));

        send_notice.send(()).expect("route loss should trigger");
        wait_notice_sent
            .recv_timeout(Duration::from_secs(2))
            .expect("route loss notice should arrive");
        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        loop {
            let second_snapshot = runtime
                .session_snapshot(LogicalSessionId::new(72))
                .expect("second session should remain registered");
            if second_snapshot.phase == SessionPhase::WaitingConnection {
                break;
            }
            assert!(
                std::time::Instant::now() < deadline,
                "session should suspend"
            );
            thread::sleep(Duration::from_millis(5));
        }

        let endpoint = runtime
            .endpoint_snapshot(&EndpointKey::new(&server_url))
            .expect("endpoint should remain registered");
        assert_eq!(
            endpoint.phase,
            EndpointPhase::Online(ConnectionGeneration::new(1))
        );
        let first_snapshot = runtime
            .session_snapshot(LogicalSessionId::new(71))
            .expect("first session should remain registered");
        assert_eq!(
            first_snapshot.phase,
            SessionPhase::Ready(ConnectionGeneration::new(1))
        );
        runtime
            .ensure_session_ready(LogicalSessionId::new(71))
            .expect("unaffected session should remain ready");
        allow_restore
            .send(())
            .expect("session restore should continue");
        runtime
            .ensure_session_ready(LogicalSessionId::new(72))
            .expect("readiness gate should wait for the current restore round");
        assert_eq!(
            first_snapshot
                .binding
                .expect("first binding should remain")
                .wire_session_id,
            71
        );
        first
            .session
            .ensure_usable()
            .expect("unaffected session should remain usable");
        assert!(!second.session.is_reconnecting());
        assert_eq!(accepted.load(Ordering::Acquire), 1);

        wait_restored
            .recv_timeout(Duration::from_secs(2))
            .expect("session should restore");
        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        loop {
            let second_snapshot = runtime
                .session_snapshot(LogicalSessionId::new(72))
                .expect("second session should remain registered");
            if second_snapshot.phase == SessionPhase::Ready(ConnectionGeneration::new(1)) {
                assert_eq!(
                    second_snapshot
                        .binding
                        .expect("replacement binding should exist")
                        .wire_session_id,
                    73
                );
                break;
            }
            assert!(
                std::time::Instant::now() < deadline,
                "session should recover"
            );
            thread::sleep(Duration::from_millis(5));
        }
        assert_eq!(accepted.load(Ordering::Acquire), 1);
        assert_eq!(runtime.connection_counts(), (1, 1));

        runtime.close_all();
        server.join().expect("server should join");
    }

    #[test]
    fn route_lost_retries_auth_start_failure_without_replacing_the_connection() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        let accepted = Arc::new(AtomicUsize::new(0));
        let accepted_server = Arc::clone(&accepted);
        let (send_notice, receive_notice) = std::sync::mpsc::channel();
        let (auth_failed, wait_auth_failed) = std::sync::mpsc::channel();
        let (allow_restore, wait_allow_restore) = std::sync::mpsc::channel();
        let (restored, wait_restored) = std::sync::mpsc::channel();
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("connection should be accepted");
            accepted_server.fetch_add(1, Ordering::AcqRel);
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
            serve_attach(&mut stream, &mut buffer, 81);

            receive_notice
                .recv_timeout(Duration::from_secs(2))
                .expect("route loss should be requested");
            write_frame(
                &mut stream,
                &SessionCloseNotice {
                    session_id: 81,
                    reason_code: SESSION_CLOSE_REASON_ROUTE_LOST,
                }
                .encode_notice()
                .expect("route loss notice should encode"),
            )
            .expect("route loss notice should send");

            let auth_start = read_next_auth_start(&mut stream, &mut buffer);
            let auth_start_header =
                parse_request_header(&auth_start).expect("retry auth start should parse");
            assert_eq!(auth_start_header.op_code, ClientOperationCode::AuthStart);
            write_frame(
                &mut stream,
                &ProtocolHeader {
                    protocol_version: PROTOCOL_VERSION,
                    header_len: HEADER_SIZE as u8,
                    op_code: ClientOperationCode::AuthStart,
                    flags: FLAG_RESPONSE,
                    status_code: ProtocolStatusCode::ErrAuthFailed,
                    reserved: 0,
                    request_id: auth_start_header.request_id,
                    session_id: 0,
                }
                .encode(&[]),
            )
            .expect("temporary auth start failure should send");
            auth_failed
                .send(())
                .expect("auth failure signal should send");

            wait_allow_restore
                .recv_timeout(Duration::from_secs(2))
                .expect("session restore should be released");
            serve_attach(&mut stream, &mut buffer, 82);
            restored.send(()).expect("restore signal should send");

            let mut sink = [0_u8; 256];
            while std::io::Read::read(&mut stream, &mut sink).unwrap_or(0) != 0 {}
        });

        let runtime = NetworkRuntime::new();
        let server_url =
            ServerUrl::parse(&format!("zydn://{address}")).expect("server URL should parse");
        let opened = runtime
            .open_session(NetworkSessionRequest {
                logical_session_id: LogicalSessionId::new(81),
                server_url: server_url.clone(),
                credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                    .expect("claim code should parse"),
                reconnect: ReconnectPolicy::Auto,
                runtime_config: NetworkRuntimeConfigHandle::default(),
            })
            .expect("session should open");

        send_notice.send(()).expect("route loss should trigger");
        wait_auth_failed
            .recv_timeout(Duration::from_secs(2))
            .expect("temporary auth failure should be observed");
        assert!(opened.session.is_reconnecting());
        assert!(!opened.session.is_terminal());
        assert_eq!(
            runtime
                .endpoint_snapshot(&EndpointKey::new(&server_url))
                .expect("endpoint should remain registered")
                .phase,
            EndpointPhase::Online(ConnectionGeneration::new(1))
        );
        assert_eq!(accepted.load(Ordering::Acquire), 1);

        allow_restore
            .send(())
            .expect("session restore should continue");
        wait_restored
            .recv_timeout(Duration::from_secs(2))
            .expect("session should restore");
        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        loop {
            let snapshot = runtime
                .session_snapshot(LogicalSessionId::new(81))
                .expect("session should remain registered");
            if snapshot.phase == SessionPhase::Ready(ConnectionGeneration::new(1)) {
                assert_eq!(
                    snapshot
                        .binding
                        .expect("replacement binding should exist")
                        .wire_session_id,
                    82
                );
                break;
            }
            assert!(
                std::time::Instant::now() < deadline,
                "session should recover"
            );
            thread::sleep(Duration::from_millis(5));
        }
        assert_eq!(accepted.load(Ordering::Acquire), 1);

        runtime.close_all();
        server.join().expect("server should join");
    }

    #[test]
    fn route_lost_restore_transport_failure_escalates_to_one_endpoint_reconnect() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        let accepted = Arc::new(AtomicUsize::new(0));
        let accepted_server = Arc::clone(&accepted);
        let (send_notice, receive_notice) = std::sync::mpsc::channel();
        let (restored, wait_restored) = std::sync::mpsc::channel();
        let server = thread::spawn(move || {
            let (mut first, _) = listener.accept().expect("initial connection should arrive");
            accepted_server.fetch_add(1, Ordering::AcqRel);
            expect_client_hello(&mut first);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
            serve_attach(&mut first, &mut buffer, 91);
            serve_attach(&mut first, &mut buffer, 92);

            receive_notice
                .recv_timeout(Duration::from_secs(2))
                .expect("route loss should be requested");
            write_frame(
                &mut first,
                &SessionCloseNotice {
                    session_id: 92,
                    reason_code: SESSION_CLOSE_REASON_ROUTE_LOST,
                }
                .encode_notice()
                .expect("route loss notice should encode"),
            )
            .expect("route loss notice should send");
            let auth_start = read_next_auth_start(&mut first, &mut buffer);
            assert_eq!(
                parse_request_header(&auth_start)
                    .expect("restore auth start should parse")
                    .op_code,
                ClientOperationCode::AuthStart
            );
            drop(first);

            let (mut replacement, _) = listener
                .accept()
                .expect("replacement connection should arrive");
            accepted_server.fetch_add(1, Ordering::AcqRel);
            expect_client_hello(&mut replacement);
            serve_attach(&mut replacement, &mut buffer, 93);
            serve_attach(&mut replacement, &mut buffer, 94);
            restored.send(()).expect("restore signal should send");

            let mut sink = [0_u8; 256];
            while std::io::Read::read(&mut replacement, &mut sink).unwrap_or(0) != 0 {}
        });

        let runtime = NetworkRuntime::new();
        let server_url =
            ServerUrl::parse(&format!("zydn://{address}")).expect("server URL should parse");
        for logical_id in [91, 92] {
            runtime
                .open_session(NetworkSessionRequest {
                    logical_session_id: LogicalSessionId::new(logical_id),
                    server_url: server_url.clone(),
                    credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                        .expect("claim code should parse"),
                    reconnect: ReconnectPolicy::Auto,
                    runtime_config: NetworkRuntimeConfigHandle::default(),
                })
                .expect("session should open");
        }

        send_notice.send(()).expect("route loss should trigger");
        wait_restored
            .recv_timeout(Duration::from_secs(4))
            .expect("endpoint should reconnect and restore both sessions");
        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        loop {
            let snapshots = [91, 92].map(|logical_id| {
                runtime
                    .session_snapshot(LogicalSessionId::new(logical_id))
                    .expect("session should remain registered")
            });
            if snapshots
                .iter()
                .all(|snapshot| snapshot.phase == SessionPhase::Ready(ConnectionGeneration::new(2)))
            {
                assert_eq!(
                    snapshots[0]
                        .binding
                        .as_ref()
                        .expect("first replacement binding should exist")
                        .wire_session_id,
                    93
                );
                assert_eq!(
                    snapshots[1]
                        .binding
                        .as_ref()
                        .expect("second replacement binding should exist")
                        .wire_session_id,
                    94
                );
                break;
            }
            assert!(
                std::time::Instant::now() < deadline,
                "both sessions should move to the replacement generation"
            );
            thread::sleep(Duration::from_millis(5));
        }
        assert_eq!(accepted.load(Ordering::Acquire), 2);
        assert_eq!(runtime.connection_counts(), (1, 1));

        runtime.close_all();
        server.join().expect("server should join");
    }

    #[test]
    fn route_lost_is_terminal_for_a_session_without_auto_reconnect() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        let (send_notice, receive_notice) = std::sync::mpsc::channel();
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("connection should arrive");
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
            serve_attach(&mut stream, &mut buffer, 101);
            receive_notice
                .recv_timeout(Duration::from_secs(2))
                .expect("route loss should be requested");
            write_frame(
                &mut stream,
                &SessionCloseNotice {
                    session_id: 101,
                    reason_code: SESSION_CLOSE_REASON_ROUTE_LOST,
                }
                .encode_notice()
                .expect("route loss notice should encode"),
            )
            .expect("route loss notice should send");
            let mut sink = [0_u8; 256];
            while std::io::Read::read(&mut stream, &mut sink).unwrap_or(0) != 0 {}
        });

        let runtime = NetworkRuntime::new();
        let server_url =
            ServerUrl::parse(&format!("zydn://{address}")).expect("server URL should parse");
        runtime
            .open_session(NetworkSessionRequest {
                logical_session_id: LogicalSessionId::new(101),
                server_url,
                credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                    .expect("claim code should parse"),
                reconnect: ReconnectPolicy::Disabled,
                runtime_config: NetworkRuntimeConfigHandle::default(),
            })
            .expect("session should open");
        send_notice.send(()).expect("route loss should trigger");

        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        loop {
            let snapshot = runtime
                .session_snapshot(LogicalSessionId::new(101))
                .expect("session should remain registered");
            if snapshot.phase == SessionPhase::Terminal {
                break;
            }
            assert!(
                std::time::Instant::now() < deadline,
                "non-reconnecting session should become terminal"
            );
            thread::sleep(Duration::from_millis(5));
        }

        runtime.close_all();
        server.join().expect("server should join");
    }

    #[test]
    fn runtime_events_use_logical_identity_and_reject_stale_generation() {
        let runtime = NetworkRuntime::new();
        let endpoint = EndpointKey::from_canonical("zydn://example.test:9736".to_owned());
        let logical_id = LogicalSessionId::new(41);
        let generation = ConnectionGeneration::new(2);
        {
            let mut matrix = runtime
                .inner
                .matrix
                .lock()
                .expect("matrix should not be poisoned");
            let revision = matrix
                .register_session(logical_id, endpoint.clone(), ReconnectPolicy::Auto)
                .expect("session should register");
            matrix
                .apply(MatrixEvent::ConnectionOnline {
                    endpoint: endpoint.clone(),
                    generation,
                })
                .expect("endpoint should become online");
            matrix
                .apply(MatrixEvent::SessionBindingReady {
                    session: logical_id,
                    revision,
                    generation,
                    wire_session_id: 71,
                })
                .expect("session should bind");
        }

        let events = Arc::new(Mutex::new(Vec::new()));
        let captured = Arc::clone(&events);
        runtime.set_event_handler(Some(Arc::new(move |event| {
            captured
                .lock()
                .expect("events should not be poisoned")
                .push(event);
        })));

        runtime.handle_session_data_changed(
            &endpoint,
            ConnectionGeneration::new(1),
            SessionDataChangedNotice { session_id: 71 },
        );
        runtime.handle_session_data_changed(
            &endpoint,
            generation,
            SessionDataChangedNotice { session_id: 71 },
        );
        runtime.mark_session_terminal(logical_id, NetworkClientError::OpenRejected);

        let events = events.lock().expect("events should not be poisoned");
        assert_eq!(events.len(), 2);
        assert!(matches!(
            &events[0],
            NetworkRuntimeEvent::SessionDataChanged { logical_session_id }
                if *logical_session_id == logical_id
        ));
        assert!(matches!(
            &events[1],
            NetworkRuntimeEvent::SessionTerminal {
                logical_session_id,
                error: NetworkClientError::OpenRejected,
            } if *logical_session_id == logical_id
        ));
    }

    #[test]
    fn shutdown_prevents_an_inflight_open_from_publishing_a_session() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        let (hello_seen_sender, hello_seen_receiver) = std::sync::mpsc::channel();
        let (release_sender, release_receiver) = std::sync::mpsc::channel();
        let (closed_sender, closed_receiver) = std::sync::mpsc::channel();
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("connection should be accepted");
            let mut hello = [0_u8; 12];
            std::io::Read::read_exact(&mut stream, &mut hello).expect("hello should arrive");
            assert_eq!(&hello[0..4], b"YDHL");
            assert_eq!(hello[5], 1);
            hello_seen_sender
                .send(())
                .expect("hello signal should send");
            release_receiver
                .recv()
                .expect("release signal should arrive");
            let _ = std::io::Write::write_all(
                &mut stream,
                &[b'Y', b'D', b'H', b'L', 1, 2, 0, 0, 0, 0, 0, 0],
            );
            let mut byte = [0_u8; 1];
            while std::io::Read::read(&mut stream, &mut byte).unwrap_or(0) != 0 {}
            closed_sender.send(()).expect("close signal should send");
        });

        let runtime = NetworkRuntime::new();
        let open_runtime = runtime.clone();
        let server_url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
        let endpoint = EndpointKey::new(&server_url);
        let open = thread::spawn(move || {
            open_runtime.open_session(NetworkSessionRequest {
                logical_session_id: LogicalSessionId::new(91),
                server_url,
                credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                    .expect("claim code should parse"),
                reconnect: ReconnectPolicy::Auto,
                runtime_config: NetworkRuntimeConfigHandle::default(),
            })
        });

        hello_seen_receiver
            .recv_timeout(Duration::from_secs(1))
            .expect("connect should reach hello");
        runtime.close_all();
        release_sender.send(()).expect("release signal should send");

        assert!(
            open.join().expect("open thread should join").is_err(),
            "inflight open must fail once shutdown begins"
        );
        assert!(
            runtime
                .session_snapshot(LogicalSessionId::new(91))
                .is_none()
        );
        assert!(runtime.endpoint_snapshot(&endpoint).is_none());
        assert_eq!(runtime.connection_counts(), (0, 0));
        closed_receiver
            .recv_timeout(Duration::from_secs(1))
            .expect("late connected socket must be closed during shutdown");
        server.join().expect("server should join");
    }
}
