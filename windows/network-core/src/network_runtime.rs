use std::collections::BTreeMap;
use std::collections::BTreeSet;
use std::fmt;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::time::Duration;
use std::time::Instant;

use crate::connection_authenticator::AuthCredentials;
use crate::disk_session::DiskSession;
use crate::error::NetworkClientError;
use crate::gateway_connection::GatewayConnection;
use crate::matrix_runtime::ConnectionAttemptId;
use crate::matrix_runtime::ConnectionGeneration;
use crate::matrix_runtime::EndpointKey;
use crate::matrix_runtime::LogicalSessionId;
use crate::matrix_runtime::MatrixEvent;
use crate::matrix_runtime::MatrixRuntime;
use crate::matrix_runtime::ReconnectPolicy;
use crate::protocol_client::SESSION_CLOSE_REASON_NORMAL_CLOSE;
use crate::protocol_client::SessionCloseNotice;
use crate::reconnectable_session::GatewayRuntime;
use crate::runtime_config::NetworkRuntimeConfigHandle;
use crate::server_url::ServerUrl;
use crate::session_describer::SessionDescriber;
use crate::session_describer::SessionMetadata;
use crate::session_opener::SessionOpener;

const ACQUIRE_WAIT_TIMEOUT: Duration = Duration::from_secs(5);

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

#[derive(Clone)]
pub struct NetworkRuntime {
    inner: Arc<NetworkRuntimeInner>,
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
    pending_sessions: Mutex<BTreeSet<LogicalSessionId>>,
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
}

impl NetworkRuntime {
    pub fn new() -> Self {
        Self {
            inner: Arc::new(NetworkRuntimeInner {
                endpoints: Mutex::new(BTreeMap::new()),
                matrix: Mutex::new(MatrixRuntime::default()),
                sessions: Mutex::new(BTreeMap::new()),
                pending_sessions: Mutex::new(BTreeSet::new()),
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

    pub fn open_session_with_setup(
        &self,
        request: NetworkSessionRequest,
        setup: impl FnOnce(&GatewayRuntime),
    ) -> Result<OpenedNetworkSession, NetworkClientError> {
        let logical_id = request.logical_session_id;
        self.reserve_session(logical_id)?;

        let endpoint = EndpointKey::new(&request.server_url);
        let acquired = match self.acquire_with_setup(&request.server_url, setup) {
            Ok(acquired) => acquired,
            Err(error) => {
                self.release_pending_session(logical_id);
                return Err(error);
            }
        };

        if let Err(error) = self.register_matrix_session(logical_id, &endpoint, request.reconnect) {
            self.release_pending_session(logical_id);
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
                return Err(error);
            }
        };

        if !is_current_connection(&acquired.runtime, &acquired.connection) {
            close_open_session(&acquired.connection, session_id);
            self.remove_matrix_session(logical_id);
            self.release_pending_session(logical_id);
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
            return Err(error);
        }

        let opened = OpenedNetworkSession {
            logical_session_id: logical_id,
            endpoint: endpoint.clone(),
            disk_id: grant.disk_id().to_owned(),
            metadata,
            session: session.clone(),
        };
        self.inner
            .sessions
            .lock()
            .expect("network runtime sessions poisoned")
            .insert(
                logical_id,
                LogicalSessionRecord {
                    endpoint: endpoint.clone(),
                    session,
                },
            );
        self.release_pending_session(logical_id);
        Ok(opened)
    }

    pub fn acquire_with_setup(
        &self,
        server_url: &ServerUrl,
        setup: impl FnOnce(&GatewayRuntime),
    ) -> Result<AcquiredEndpoint, NetworkClientError> {
        let key = EndpointKey::new(server_url);
        let entry = {
            let mut endpoints = self
                .inner
                .endpoints
                .lock()
                .expect("network runtime endpoints poisoned");
            if self.is_closing() {
                return Err(NetworkClientError::SessionUnavailable);
            }
            Arc::clone(endpoints.entry(key.clone()).or_insert_with(|| {
                Arc::new(EndpointEntry {
                    state: Mutex::new(EndpointState::Empty),
                    changed: Condvar::new(),
                    next_generation: Mutex::new(0),
                })
            }))
        };

        let deadline = Instant::now() + ACQUIRE_WAIT_TIMEOUT;
        let mut state = entry.state.lock().expect("network endpoint state poisoned");
        loop {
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
                    *state = EndpointState::Connecting(binding.clone());
                    drop(state);
                    setup(&binding.runtime);
                    let result = connection.connect();
                    let mut current = entry.state.lock().expect("network endpoint state poisoned");
                    match result {
                        Ok(()) => {
                            *current = EndpointState::Ready(binding.clone());
                            entry.changed.notify_all();
                            self.mark_online(&key, generation);
                            return Ok(AcquiredEndpoint {
                                connection,
                                runtime: binding.runtime,
                                generation,
                            });
                        }
                        Err(error) => {
                            *current = EndpointState::Empty;
                            entry.changed.notify_all();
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
                    *state = EndpointState::Connecting(replacement.clone());
                    drop(state);
                    old_runtime.close();
                    setup(&replacement.runtime);
                    let result = connection.connect();
                    let mut current = entry.state.lock().expect("network endpoint state poisoned");
                    match result {
                        Ok(()) => {
                            *current = EndpointState::Ready(replacement.clone());
                            entry.changed.notify_all();
                            self.mark_online(&key, generation);
                            return Ok(AcquiredEndpoint {
                                connection,
                                runtime: replacement.runtime,
                                generation,
                            });
                        }
                        Err(error) => {
                            *current = EndpointState::Empty;
                            entry.changed.notify_all();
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
                self.close_endpoint(&endpoint);
            }
        }
    }

    pub fn close_all(&self) {
        *self
            .inner
            .closing
            .lock()
            .expect("network runtime closing poisoned") = true;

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
        for (logical_id, record) in sessions {
            let _ = record.session.close();
            self.remove_matrix_session(logical_id);
        }

        let endpoints = self
            .inner
            .endpoints
            .lock()
            .expect("network runtime endpoints poisoned")
            .values()
            .cloned()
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

    fn mark_offline(&self, endpoint: &EndpointKey, generation: ConnectionGeneration) {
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

    fn mark_session_terminal(&self, logical_id: LogicalSessionId, _error: NetworkClientError) {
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

    fn reserve_session(&self, logical_id: LogicalSessionId) -> Result<(), NetworkClientError> {
        if self.is_closing() {
            return Err(NetworkClientError::SessionUnavailable);
        }
        let mut pending = self
            .inner
            .pending_sessions
            .lock()
            .expect("network runtime pending sessions poisoned");
        let sessions = self
            .inner
            .sessions
            .lock()
            .expect("network runtime sessions poisoned");
        if sessions.contains_key(&logical_id) || !pending.insert(logical_id) {
            return Err(NetworkClientError::InvalidState("logical_session"));
        }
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

    fn close_endpoint(&self, endpoint: &EndpointKey) {
        let runtime = {
            let endpoints = self
                .inner
                .endpoints
                .lock()
                .expect("network runtime endpoints poisoned");
            let Some(entry) = endpoints.get(endpoint) else {
                return;
            };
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
        runtime.set_logical_session_terminal_handler(Some(Arc::new(move |logical_id, _error| {
            if let Some(inner) = weak_inner.upgrade() {
                let runtime = NetworkRuntime { inner };
                let mut matrix = runtime
                    .inner
                    .matrix
                    .lock()
                    .expect("network runtime matrix poisoned");
                let logical_id = LogicalSessionId::new(logical_id);
                let Some(revision) = matrix.session(logical_id).map(|state| state.revision) else {
                    return;
                };
                let _ = matrix.apply(MatrixEvent::SessionTerminal {
                    session: logical_id,
                    revision,
                });
            }
        })));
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
        let _ = connection.send_session_close_notice(SessionCloseNotice {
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

        let auth_start = read_frame_into(&mut stream, &mut buffer)
            .expect("auth start should arrive")
            .to_vec();
        let auth_start_header = parse_request_header(&auth_start).expect("auth start should parse");
        assert_eq!(auth_start_header.op_code, ClientOperationCode::AuthStart);
        let mut auth_start_body = Vec::new();
        auth_start_body.push(1);
        auth_start_body.extend_from_slice(&16u16.to_be_bytes());
        auth_start_body.extend_from_slice(&[7u8; 16]);
        auth_start_body.extend_from_slice(&3u16.to_be_bytes());
        auth_start_body.extend_from_slice(b"tok");
        write_frame(
            &mut stream,
            &response(
                ClientOperationCode::AuthStart,
                auth_start_header.request_id,
                0,
                &auth_start_body,
            ),
        )
        .expect("auth start response should arrive");

        let auth_finish = read_frame_into(&mut stream, &mut buffer)
            .expect("auth finish should arrive")
            .to_vec();
        let auth_finish_header =
            parse_request_header(&auth_finish).expect("auth finish should parse");
        assert_eq!(auth_finish_header.op_code, ClientOperationCode::AuthFinish);
        write_frame(
            &mut stream,
            &response(
                ClientOperationCode::AuthFinish,
                auth_finish_header.request_id,
                0,
                &1u64.to_be_bytes(),
            ),
        )
        .expect("auth finish response should arrive");

        let session_open = read_frame_into(&mut stream, &mut buffer)
            .expect("session open should arrive")
            .to_vec();
        let session_open_header =
            parse_request_header(&session_open).expect("session open should parse");
        assert_eq!(
            session_open_header.op_code,
            ClientOperationCode::SessionOpen
        );
        let session_id = 77;
        write_frame(
            &mut stream,
            &response(
                ClientOperationCode::SessionOpen,
                session_open_header.request_id,
                session_id,
                &[],
            ),
        )
        .expect("session open response should arrive");

        let describe = read_frame_into(&mut stream, &mut buffer)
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
            &mut stream,
            &response(
                ClientOperationCode::SessionDescribe,
                describe_header.request_id,
                session_id,
                &describe_body,
            ),
        )
        .expect("describe response should arrive");
        thread::sleep(Duration::from_millis(100));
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
    fn endpoint_generation_allocator_is_monotonic() {
        let entry = Arc::new(EndpointEntry {
            state: Mutex::new(EndpointState::Empty),
            changed: Condvar::new(),
            next_generation: Mutex::new(0),
        });
        assert_eq!(allocate_generation(&entry).get(), 1);
        assert_eq!(allocate_generation(&entry).get(), 2);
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
}
