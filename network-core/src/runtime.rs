use std::collections::HashMap;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;

use crate::codec::PayloadCodec;
use crate::connection::ConnectionConfig;
use crate::diagnostics::NetworkDisconnectDiagnostic;
use crate::endpoint::Endpoint;
use crate::error::NetworkClientError;
use crate::session::SessionInner;
use crate::types::AuthCredentials;
use crate::types::LogicalSessionId;
use crate::types::ReconnectPolicy;
use crate::types::ServerUrl;
use crate::types::SessionCloseReason;
use crate::types::SessionLifecycleState;

#[derive(Debug, Clone)]
pub(crate) struct RuntimeConfig {
    pub bootstrap_budget: std::time::Duration,
    pub connection: ConnectionConfig,
    pub control_timeout: std::time::Duration,
    pub reconnect_backoff_initial: std::time::Duration,
    pub reconnect_backoff_max: std::time::Duration,
    #[cfg(feature = "test-support")]
    pub fail_next_recovery_spawns: Option<Arc<std::sync::atomic::AtomicUsize>>,
}

impl Default for RuntimeConfig {
    fn default() -> Self {
        Self {
            bootstrap_budget: crate::transport::BOOTSTRAP_BUDGET,
            connection: ConnectionConfig::default(),
            control_timeout: std::time::Duration::from_secs(5),
            reconnect_backoff_initial: std::time::Duration::from_millis(250),
            reconnect_backoff_max: std::time::Duration::from_secs(5),
            #[cfg(feature = "test-support")]
            fail_next_recovery_spawns: None,
        }
    }
}

pub struct NetworkSessionRequest {
    pub logical_session_id: LogicalSessionId,
    pub server_url: ServerUrl,
    pub credentials: AuthCredentials,
    pub reconnect: ReconnectPolicy,
    pub codec: Arc<dyn PayloadCodec>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
#[allow(clippy::large_enum_variant)]
pub enum NetworkRuntimeEvent {
    SessionTerminal {
        logical_session_id: LogicalSessionId,
        error: NetworkClientError,
    },
    SessionDataChanged {
        logical_session_id: LogicalSessionId,
    },
    RemoteSessionClosed {
        logical_session_id: LogicalSessionId,
        reason: SessionCloseReason,
    },
    ConnectionDisconnected {
        endpoint: ServerUrl,
        generation: u64,
        diagnostic: NetworkDisconnectDiagnostic,
    },
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SessionStatus {
    pub lifecycle: SessionLifecycleState,
    pub connection_available: bool,
    pub reconnecting: bool,
    pub auto_reconnect: bool,
}

#[derive(Default)]
struct RuntimeState {
    endpoints: HashMap<ServerUrl, Arc<Endpoint>>,
    sessions: HashMap<LogicalSessionId, Arc<SessionInner>>,
}

impl RuntimeState {
    fn endpoint(&mut self, url: &ServerUrl, runtime: &Arc<RuntimeInner>) -> Arc<Endpoint> {
        self.endpoints
            .entry(url.clone())
            .or_insert_with(|| {
                Endpoint::new(url.clone(), Arc::downgrade(runtime), runtime.config.clone())
            })
            .clone()
    }

    fn contains_endpoint(&self, endpoint: &Endpoint) -> bool {
        self.endpoints
            .get(&endpoint.url)
            .is_some_and(|e| std::ptr::eq(e.as_ref(), endpoint))
    }
}

type EventHandler = Arc<dyn Fn(NetworkRuntimeEvent) + Send + Sync>;

pub(crate) struct RuntimeInner {
    pub(crate) config: RuntimeConfig,
    closing: AtomicBool,
    close_done: Mutex<bool>,
    close_cv: Condvar,
    state: Mutex<RuntimeState>,
    event_handler: Mutex<Option<EventHandler>>,
}

impl RuntimeInner {
    fn new(config: RuntimeConfig) -> Arc<Self> {
        Arc::new(Self {
            config,
            closing: AtomicBool::new(false),
            close_done: Mutex::new(false),
            close_cv: Condvar::new(),
            state: Mutex::new(RuntimeState::default()),
            event_handler: Mutex::new(None),
        })
    }

    pub(crate) fn is_closing(&self) -> bool {
        self.closing.load(Ordering::Acquire)
    }

    pub(crate) fn emit(&self, event: NetworkRuntimeEvent) {
        if self.is_closing() {
            return;
        }
        let handler = self
            .event_handler
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone();
        if let Some(handler) = handler {
            handler(event);
        }
    }

    pub(crate) fn emit_session_terminal(
        &self,
        logical_session_id: LogicalSessionId,
        error: NetworkClientError,
    ) {
        self.emit(NetworkRuntimeEvent::SessionTerminal {
            logical_session_id,
            error,
        });
    }

    pub(crate) fn emit_session_data_changed(&self, logical_session_id: LogicalSessionId) {
        self.emit(NetworkRuntimeEvent::SessionDataChanged { logical_session_id });
    }

    pub(crate) fn emit_remote_session_closed(
        &self,
        logical_session_id: LogicalSessionId,
        reason: SessionCloseReason,
    ) {
        self.emit(NetworkRuntimeEvent::RemoteSessionClosed {
            logical_session_id,
            reason,
        });
    }

    pub(crate) fn emit_connection_disconnected(
        &self,
        endpoint: &Endpoint,
        generation: u64,
        diagnostic: NetworkDisconnectDiagnostic,
    ) {
        if self.is_closing() {
            return;
        }
        let still_registered = {
            let state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            state.contains_endpoint(endpoint)
        };
        if !still_registered {
            return;
        }
        self.emit(NetworkRuntimeEvent::ConnectionDisconnected {
            endpoint: endpoint.url.clone(),
            generation,
            diagnostic,
        });
    }

    pub(crate) fn sessions_for_endpoint(&self, endpoint: &Endpoint) -> Vec<Arc<SessionInner>> {
        let state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        state
            .sessions
            .values()
            .filter(|session| session.belongs_to(endpoint))
            .cloned()
            .collect()
    }

    pub(crate) fn auto_sessions_waiting_for_endpoint(
        &self,
        endpoint: &Endpoint,
    ) -> Vec<Arc<SessionInner>> {
        let mut sessions = self.sessions_for_endpoint(endpoint);
        sessions.retain(|session| {
            session.is_auto_reconnect()
                && session.lifecycle_state() == SessionLifecycleState::WaitingBinding
        });
        sessions.sort_by_key(|session| session.logical_session_id());
        sessions
    }

    pub(crate) fn remove_session(&self, logical_session_id: LogicalSessionId) {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        state.sessions.remove(&logical_session_id);
    }

    pub(crate) fn reclaim_endpoint_if_idle(&self, endpoint: &Endpoint) {
        {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            if !state.contains_endpoint(endpoint)
                || state
                    .sessions
                    .values()
                    .any(|session| session.belongs_to(endpoint))
                || !endpoint.is_idle()
            {
                return;
            }
            state.endpoints.remove(&endpoint.url);
        }
        endpoint.shutdown_and_join();
    }

    pub(crate) fn close_all(self: &Arc<Self>) {
        {
            let mut done = self.close_done.lock().unwrap_or_else(|e| e.into_inner());
            if *done {
                return;
            }
            if self.closing.swap(true, Ordering::AcqRel) {
                while !*done {
                    done = self.close_cv.wait(done).unwrap_or_else(|e| e.into_inner());
                }
                return;
            }
        }
        self.shutdown_inner();
        {
            let mut done = self.close_done.lock().unwrap_or_else(|e| e.into_inner());
            *done = true;
            self.close_cv.notify_all();
        }
    }

    fn shutdown_inner(&self) {
        let sessions: Vec<Arc<SessionInner>> = {
            let state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            state.sessions.values().cloned().collect()
        };
        let plans: Vec<(Arc<SessionInner>, crate::session::StopPlan)> = sessions
            .iter()
            .filter_map(|session| {
                session
                    .begin_hard_close()
                    .map(|plan| (Arc::clone(session), plan))
            })
            .collect();
        let endpoints: Vec<Arc<Endpoint>> = {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            state.sessions.clear();
            state
                .endpoints
                .drain()
                .map(|(_, endpoint)| endpoint)
                .collect()
        };
        for endpoint in endpoints {
            endpoint.shutdown_and_join();
        }
        for (session, plan) in plans {
            session.finish_hard_close(plan);
        }
        for session in sessions {
            session.wait_cleanup_done();
        }
    }
}

impl Drop for RuntimeInner {
    fn drop(&mut self) {
        let first = !self.closing.swap(true, Ordering::AcqRel);
        if !first {
            return;
        }
        self.shutdown_inner();
        let mut done = self.close_done.lock().unwrap_or_else(|e| e.into_inner());
        *done = true;
        self.close_cv.notify_all();
    }
}

#[derive(Clone)]
pub struct NetworkRuntime {
    inner: Arc<RuntimeInner>,
}

impl Default for NetworkRuntime {
    fn default() -> Self {
        Self::new()
    }
}

impl NetworkRuntime {
    pub fn new() -> Self {
        Self {
            inner: RuntimeInner::new(RuntimeConfig::default()),
        }
    }

    #[cfg(feature = "test-support")]
    pub(crate) fn with_config(config: RuntimeConfig) -> Self {
        Self {
            inner: RuntimeInner::new(config),
        }
    }

    pub fn set_event_handler<F>(&self, handler: F)
    where
        F: Fn(NetworkRuntimeEvent) + Send + Sync + 'static,
    {
        *self
            .inner
            .event_handler
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = Some(Arc::new(handler));
    }

    pub fn clear_event_handler(&self) {
        *self
            .inner
            .event_handler
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = None;
    }

    pub fn open_session(
        &self,
        request: NetworkSessionRequest,
    ) -> Result<crate::DiskSession, NetworkClientError> {
        if request.logical_session_id.get() == 0 {
            return Err(NetworkClientError::InvalidArgument("logical_session_id"));
        }
        let (endpoint, session) = {
            let mut state = self.inner.state.lock().unwrap_or_else(|e| e.into_inner());
            if self.inner.is_closing() {
                return Err(NetworkClientError::SessionUnavailable);
            }
            if state.sessions.contains_key(&request.logical_session_id) {
                return Err(NetworkClientError::InvalidState("logical_session_id"));
            }
            let endpoint = state.endpoint(&request.server_url, &self.inner);
            let session = SessionInner::new(
                request.logical_session_id,
                Arc::clone(&endpoint),
                request.credentials,
                request.reconnect,
                request.codec,
                self.inner.config.control_timeout,
                Arc::downgrade(&self.inner),
            );
            state
                .sessions
                .insert(request.logical_session_id, Arc::clone(&session));
            (endpoint, session)
        };

        let opened = endpoint
            .ensure_connected()
            .and_then(|connection| session.initial_open(&connection));
        if let Err(error) = opened {
            session.abort_opening();
            return Err(error);
        }
        if self.inner.is_closing() {
            session.abort_opening();
            return Err(NetworkClientError::SessionUnavailable);
        }
        Ok(crate::DiskSession::from_inner(session))
    }

    /// Acquires an endpoint lease and ensures the current connection generation
    /// is established. The lease is released on drop.
    pub fn acquire_endpoint(
        &self,
        server_url: &ServerUrl,
    ) -> Result<EndpointLease, NetworkClientError> {
        let (endpoint, lease_id) = {
            let mut state = self.inner.state.lock().unwrap_or_else(|e| e.into_inner());
            if self.inner.is_closing() {
                return Err(NetworkClientError::SessionUnavailable);
            }
            let endpoint = state.endpoint(server_url, &self.inner);
            let lease_id = endpoint.reserve_lease();
            (endpoint, lease_id)
        };
        match endpoint.ensure_connected() {
            Ok(_) => Ok(EndpointLease {
                endpoint,
                lease_id: Some(lease_id),
            }),
            Err(error) => {
                endpoint.release_lease(lease_id);
                Err(error)
            }
        }
    }

    pub fn connection_count(&self) -> usize {
        let endpoints: Vec<Arc<Endpoint>> = {
            let state = self.inner.state.lock().unwrap_or_else(|e| e.into_inner());
            state.endpoints.values().cloned().collect()
        };
        endpoints
            .iter()
            .filter(|endpoint| endpoint.current_connection().is_some())
            .count()
    }

    pub fn endpoint_count(&self) -> usize {
        self.inner
            .state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .endpoints
            .len()
    }

    pub fn close_all(&self) {
        self.inner.close_all();
    }
}

/// Endpoint occupancy lease returned by [`NetworkRuntime::acquire_endpoint`].
///
/// While held, the lease prevents idle endpoint reclamation and keeps the
/// endpoint's physical connection available. Dropping the lease releases it;
/// the endpoint is reclaimed and its physical connection closed only when no
/// logical session (including an opening session), no cleanup operation and no
/// other lease remains for that endpoint.
pub struct EndpointLease {
    endpoint: Arc<Endpoint>,
    lease_id: Option<u64>,
}

impl EndpointLease {
    pub fn server_url(&self) -> &ServerUrl {
        &self.endpoint.url
    }
}

impl Drop for EndpointLease {
    fn drop(&mut self) {
        if let Some(lease_id) = self.lease_id.take() {
            self.endpoint.release_lease(lease_id);
        }
    }
}

impl std::fmt::Debug for EndpointLease {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("EndpointLease")
            .field("server_url", &self.endpoint.url)
            .field("lease_id", &self.lease_id)
            .finish()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn default_runtime_config_uses_protocol_budgets() {
        let config = RuntimeConfig::default();
        assert_eq!(config.bootstrap_budget, std::time::Duration::from_secs(5));
        assert_eq!(config.control_timeout, std::time::Duration::from_secs(5));
        assert_eq!(
            config.connection.heartbeat_interval,
            std::time::Duration::from_secs(5)
        );
        assert_eq!(
            config.connection.heartbeat_timeout,
            std::time::Duration::from_secs(15)
        );
    }

    #[test]
    fn retired_endpoint_cannot_reclaim_replacement_at_same_url() {
        let runtime = RuntimeInner::new(RuntimeConfig::default());
        let url = ServerUrl::parse("zydn://127.0.0.1:7000").unwrap();
        let previous = runtime.state.lock().unwrap().endpoint(&url, &runtime);
        runtime.reclaim_endpoint_if_idle(&previous);
        let replacement = runtime.state.lock().unwrap().endpoint(&url, &runtime);
        runtime.reclaim_endpoint_if_idle(&previous);
        assert!(
            runtime
                .state
                .lock()
                .unwrap()
                .contains_endpoint(&replacement)
        );
        assert!(!replacement.is_closed());
        runtime.reclaim_endpoint_if_idle(&replacement);
        assert!(replacement.is_closed());
    }
}
