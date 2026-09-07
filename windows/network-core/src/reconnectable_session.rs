use std::collections::BTreeMap;
use std::fmt;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::TryLockError;
use std::sync::Weak;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::thread;
use std::time::Duration;

use super::connection_authenticator::AuthCredentials;
use super::connection_authenticator::ConnectionAuthenticator;
use super::error::NetworkClientError;
use super::gateway_connection::GatewayConnection;
use super::protocol_client::SESSION_CLOSE_REASON_NORMAL_CLOSE;
use super::protocol_client::SessionCloseNotice;
use super::server_url::ServerUrl;
use super::session_describer::SessionDescriber;
use super::session_describer::SessionMetadata;
use super::session_opener::SessionOpener;

type GenerationHandler = Arc<dyn Fn(u64) + Send + Sync>;
type RecoveryHandler = Arc<dyn Fn(u64, u64) + Send + Sync>;
type SessionBindingHandler = Arc<dyn Fn(u64, u64, u64) + Send + Sync>;
type LogicalSessionTerminalHandler = Arc<dyn Fn(u64, NetworkClientError) + Send + Sync>;
type GenerationSessionNoticeHandler = Arc<dyn Fn(u64, SessionCloseNotice) + Send + Sync>;
type GenerationSessionDataChangedHandler =
    Arc<dyn Fn(u64, super::protocol_client::SessionDataChangedNotice) + Send + Sync>;

pub(crate) const RECONNECT_STATE_ONLINE: u8 = 0;
pub(crate) const RECONNECT_STATE_SUSPENDED: u8 = 1;
pub(crate) const RECONNECT_STATE_RECONNECTING: u8 = 2;
pub(crate) const RECONNECT_STATE_TERMINAL: u8 = 3;
pub(crate) const RECONNECT_STATE_CLOSING: u8 = 4;

#[cfg(not(test))]
const RECONNECT_INITIAL_BACKOFF: Duration = Duration::from_millis(250);
#[cfg(test)]
const RECONNECT_INITIAL_BACKOFF: Duration = Duration::from_millis(10);
#[cfg(not(test))]
const RECONNECT_MAX_BACKOFF: Duration = Duration::from_secs(5);
#[cfg(test)]
const RECONNECT_MAX_BACKOFF: Duration = Duration::from_millis(100);

#[derive(Debug, Clone)]
pub(crate) struct SessionBinding {
    pub(crate) connection: Arc<GatewayConnection>,
    pub(crate) session_id: u64,
    pub(crate) generation: u64,
}

#[derive(Clone)]
pub struct GatewayRuntime {
    inner: Arc<GatewayRuntimeInner>,
}

impl fmt::Debug for GatewayRuntime {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        let state = self.inner.state.lock().expect("gateway runtime poisoned");
        formatter
            .debug_struct("GatewayRuntime")
            .field("server_url", &self.inner.server_url)
            .field(
                "generation",
                &state.current.as_ref().map(|binding| binding.generation),
            )
            .field("phase", &state.phase)
            .field("attempt_count", &state.attempt_count)
            .finish()
    }
}

struct GatewayRuntimeInner {
    server_url: ServerUrl,
    state: Mutex<GatewayRuntimeState>,
    wake: Condvar,
    control_lane: Mutex<()>,
    reconnect_coordinator: Mutex<Option<Weak<ReconnectCoordinator>>>,
    handlers: Mutex<RuntimeHandlers>,
}

struct GatewayRuntimeState {
    phase: u8,
    current: Option<RuntimeBinding>,
    next_generation: u64,
    reconnect_requested: bool,
    closing: bool,
    attempt_count: u64,
    last_attempt_failure: Option<(u64, NetworkClientError)>,
}

#[derive(Clone)]
struct RuntimeBinding {
    connection: Arc<GatewayConnection>,
    generation: u64,
}

#[derive(Clone, Default)]
struct RuntimeHandlers {
    session_notice: Option<Arc<dyn Fn(SessionCloseNotice) + Send + Sync>>,
    session_data_changed:
        Option<Arc<dyn Fn(super::protocol_client::SessionDataChangedNotice) + Send + Sync>>,
    session_terminal: Option<Arc<dyn Fn(u64, NetworkClientError) + Send + Sync>>,
    disconnect: Option<Arc<dyn Fn() + Send + Sync>>,
    disconnect_observer:
        Option<Arc<dyn Fn(crate::diagnostics::NetworkDisconnectDiagnostic) + Send + Sync>>,
    connection_online: Option<GenerationHandler>,
    connection_offline: Option<GenerationHandler>,
    connection_recovering: Option<RecoveryHandler>,
    session_binding_ready: Option<SessionBindingHandler>,
    logical_session_terminal: Option<LogicalSessionTerminalHandler>,
    generation_session_notice: Option<GenerationSessionNoticeHandler>,
    generation_session_data_changed: Option<GenerationSessionDataChangedHandler>,
}

impl GatewayRuntime {
    pub fn new(connection: Arc<GatewayConnection>) -> Self {
        Self::new_with_generation(connection, 1)
    }

    pub(crate) fn new_with_generation(
        connection: Arc<GatewayConnection>,
        initial_generation: u64,
    ) -> Self {
        let initial_generation = initial_generation.max(1);
        let inner = Arc::new(GatewayRuntimeInner {
            server_url: connection.server_url().clone(),
            state: Mutex::new(GatewayRuntimeState {
                phase: RECONNECT_STATE_ONLINE,
                current: Some(RuntimeBinding {
                    connection: connection.clone(),
                    generation: initial_generation,
                }),
                next_generation: initial_generation,
                reconnect_requested: false,
                closing: false,
                attempt_count: 0,
                last_attempt_failure: None,
            }),
            wake: Condvar::new(),
            control_lane: Mutex::new(()),
            reconnect_coordinator: Mutex::new(None),
            handlers: Mutex::new(RuntimeHandlers::default()),
        });
        let runtime = Self { inner };
        runtime.install_disconnect_handler(&connection, initial_generation);
        runtime
    }

    pub fn server_url(&self) -> &ServerUrl {
        &self.inner.server_url
    }

    pub fn same_instance(&self, other: &Self) -> bool {
        Arc::ptr_eq(&self.inner, &other.inner)
    }

    pub fn connection(&self) -> Option<Arc<GatewayConnection>> {
        let state = self.inner.state.lock().expect("gateway runtime poisoned");
        state.current.as_ref().and_then(|binding| {
            binding
                .connection
                .is_connected()
                .then(|| Arc::clone(&binding.connection))
        })
    }

    pub fn current_generation(&self) -> u64 {
        let state = self.inner.state.lock().expect("gateway runtime poisoned");
        state
            .current
            .as_ref()
            .map(|binding| binding.generation)
            .unwrap_or(state.next_generation)
    }

    pub fn wait_for_connection(&self, timeout: Duration) -> Option<Arc<GatewayConnection>> {
        let deadline = std::time::Instant::now() + timeout;
        let mut state = self.inner.state.lock().expect("gateway runtime poisoned");

        loop {
            if state.closing || state.phase == RECONNECT_STATE_TERMINAL {
                return None;
            }
            if let Some(binding) = state.current.as_ref()
                && binding.connection.is_connected()
            {
                return Some(Arc::clone(&binding.connection));
            }

            let remaining = deadline.saturating_duration_since(std::time::Instant::now());
            if remaining.is_zero() {
                return None;
            }
            let (next_state, wait_result) = self
                .inner
                .wake
                .wait_timeout(state, remaining)
                .expect("gateway runtime poisoned");
            if wait_result.timed_out() {
                return None;
            }
            state = next_state;
        }
    }

    pub fn has_auto_reconnect_sessions(&self) -> bool {
        self.reconnect_coordinator()
            .is_some_and(|coordinator| coordinator.has_open_sessions())
    }

    pub fn is_recovering(&self) -> bool {
        let state = self.inner.state.lock().expect("gateway runtime poisoned");
        matches!(
            state.phase,
            RECONNECT_STATE_SUSPENDED | RECONNECT_STATE_RECONNECTING
        ) && self.has_auto_reconnect_sessions()
    }

    pub fn run_control<T>(&self, operation: impl FnOnce() -> T) -> T {
        let _lane = self
            .inner
            .control_lane
            .lock()
            .expect("gateway control lane poisoned");
        operation()
    }

    pub fn set_session_notice_handler(
        &self,
        handler: Option<Arc<dyn Fn(SessionCloseNotice) + Send + Sync>>,
    ) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .session_notice = handler;
        self.apply_handlers_to_live_connections();
    }

    pub fn set_session_data_changed_handler(
        &self,
        handler: Option<
            Arc<dyn Fn(super::protocol_client::SessionDataChangedNotice) + Send + Sync>,
        >,
    ) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .session_data_changed = handler;
        self.apply_handlers_to_live_connections();
    }

    pub fn set_session_terminal_handler(
        &self,
        handler: Option<Arc<dyn Fn(u64, NetworkClientError) + Send + Sync>>,
    ) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .session_terminal = handler;
    }

    pub fn set_disconnect_handler(&self, handler: Option<Arc<dyn Fn() + Send + Sync>>) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .disconnect = handler;
        self.apply_handlers_to_live_connections();
    }

    pub fn set_disconnect_observer(
        &self,
        observer: Option<
            Arc<dyn Fn(crate::diagnostics::NetworkDisconnectDiagnostic) + Send + Sync>,
        >,
    ) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .disconnect_observer = observer;
        self.apply_handlers_to_live_connections();
    }

    pub(crate) fn set_connection_online_handler(&self, handler: Option<GenerationHandler>) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .connection_online = handler;
    }

    pub(crate) fn set_connection_offline_handler(&self, handler: Option<GenerationHandler>) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .connection_offline = handler;
    }

    pub(crate) fn set_connection_recovering_handler(&self, handler: Option<RecoveryHandler>) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .connection_recovering = handler;
    }

    pub(crate) fn set_session_binding_handler(&self, handler: Option<SessionBindingHandler>) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .session_binding_ready = handler;
    }

    pub(crate) fn set_logical_session_terminal_handler(
        &self,
        handler: Option<LogicalSessionTerminalHandler>,
    ) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .logical_session_terminal = handler;
    }

    pub(crate) fn set_generation_session_notice_handler(
        &self,
        handler: Option<GenerationSessionNoticeHandler>,
    ) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .generation_session_notice = handler;
        self.apply_handlers_to_live_connections();
    }

    pub(crate) fn set_generation_session_data_changed_handler(
        &self,
        handler: Option<GenerationSessionDataChangedHandler>,
    ) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .generation_session_data_changed = handler;
        self.apply_handlers_to_live_connections();
    }

    pub(crate) fn register_session_with_logical_id(
        &self,
        logical_session_id: u64,
        connection: Arc<GatewayConnection>,
        session_id: u64,
        credentials: AuthCredentials,
        expected_metadata: SessionMetadata,
    ) -> Result<Arc<ReconnectSession>, NetworkClientError> {
        self.ensure_reconnect_coordinator().register_session(
            logical_session_id,
            connection,
            session_id,
            credentials,
            expected_metadata,
        )
    }

    pub(crate) fn ensure_reconnect_coordinator(&self) -> Arc<ReconnectCoordinator> {
        let mut slot = self
            .inner
            .reconnect_coordinator
            .lock()
            .expect("gateway reconnect coordinator poisoned");
        if let Some(coordinator) = slot.as_ref().and_then(Weak::upgrade) {
            return coordinator;
        }
        let coordinator = ReconnectCoordinator::new(self.clone());
        *slot = Some(Arc::downgrade(&coordinator));
        coordinator
    }

    fn reconnect_coordinator(&self) -> Option<Arc<ReconnectCoordinator>> {
        self.inner
            .reconnect_coordinator
            .lock()
            .expect("gateway reconnect coordinator poisoned")
            .as_ref()
            .and_then(Weak::upgrade)
    }

    fn force_close_reconnect_sessions(&self) {
        if let Some(coordinator) = self.reconnect_coordinator() {
            coordinator.force_close_sessions();
        }
    }

    fn reconnect_connection_lost(&self, generation: u64) {
        if let Some(coordinator) = self.reconnect_coordinator() {
            coordinator.connection_lost(generation);
        }
    }

    fn reconnect_connection_failed(&self, error: NetworkClientError) {
        if let Some(coordinator) = self.reconnect_coordinator() {
            coordinator.mark_all_terminal(error);
        }
    }

    fn install_disconnect_handler(&self, connection: &Arc<GatewayConnection>, generation: u64) {
        let inner = Arc::downgrade(&self.inner);
        connection.add_disconnect_handler(Arc::new(move || {
            if let Some(inner) = inner.upgrade() {
                GatewayRuntime { inner }.connection_lost(generation);
            }
        }));

        let inner = Arc::downgrade(&self.inner);
        connection.add_disconnect_error_handler(Arc::new(move |error| {
            if let Some(inner) = inner.upgrade() {
                GatewayRuntime { inner }.connection_failed(generation, error);
            }
        }));
    }

    fn configure_connection(&self, connection: &Arc<GatewayConnection>, generation: u64) {
        self.install_disconnect_handler(connection, generation);
        let handlers = self
            .inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .clone();
        apply_session_handlers(connection, generation, &handlers);
        connection.set_disconnect_handler(handlers.disconnect.clone());
        connection.set_disconnect_observer(handlers.disconnect_observer.clone());
    }

    fn apply_handlers_to_live_connections(&self) {
        let connections = {
            let state = self.inner.state.lock().expect("gateway runtime poisoned");
            state
                .current
                .iter()
                .map(|binding| (Arc::clone(&binding.connection), binding.generation))
                .collect::<Vec<_>>()
        };
        let handlers = self
            .inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .clone();
        for (connection, generation) in connections {
            apply_session_handlers(&connection, generation, &handlers);
            connection.set_disconnect_handler(handlers.disconnect.clone());
            connection.set_disconnect_observer(handlers.disconnect_observer.clone());
        }
    }

    fn connect_replacement(
        &self,
        connection: Arc<GatewayConnection>,
        generation: u64,
    ) -> Result<(), NetworkClientError> {
        connection.connect()?;
        {
            let mut state = self.inner.state.lock().expect("gateway runtime poisoned");
            if state.closing {
                return Err(NetworkClientError::SessionUnavailable);
            }
            if state.reconnect_requested || !connection.is_connected() {
                return Err(NetworkClientError::SessionUnavailable);
            }
            state.current = Some(RuntimeBinding {
                connection: connection.clone(),
                generation,
            });
            state.phase = RECONNECT_STATE_RECONNECTING;
        }
        self.notify_connection_online(generation);
        self.inner.wake.notify_all();
        Ok(())
    }

    fn candidate_is_current(&self, connection: &Arc<GatewayConnection>, generation: u64) -> bool {
        let state = self.inner.state.lock().expect("gateway runtime poisoned");
        !state.closing
            && state.current.as_ref().is_some_and(|binding| {
                binding.generation == generation && Arc::ptr_eq(&binding.connection, connection)
            })
            && connection.is_connected()
    }

    fn wait_on_current(&self, timeout: Duration) -> Result<(), NetworkClientError> {
        let state = self.inner.state.lock().expect("gateway runtime poisoned");
        if state.closing || state.current.is_none() {
            return Err(NetworkClientError::SessionUnavailable);
        }
        let (state, _) = self
            .inner
            .wake
            .wait_timeout(state, timeout)
            .expect("gateway runtime poisoned");
        if state.closing || state.current.is_none() {
            Err(NetworkClientError::SessionUnavailable)
        } else {
            Ok(())
        }
    }

    fn wait_before_retry(&self, timeout: Duration) -> bool {
        let state = self.inner.state.lock().expect("gateway runtime poisoned");
        let (state, _) = self
            .inner
            .wake
            .wait_timeout(state, timeout)
            .expect("gateway runtime poisoned");
        !state.closing
    }

    fn drop_current_connection(&self, generation: u64, failure: Option<NetworkClientError>) {
        let connection = {
            let mut state = self.inner.state.lock().expect("gateway runtime poisoned");
            if let Some(error) = failure {
                state.last_attempt_failure = Some((state.attempt_count, error));
            }
            let Some(binding) = state.current.take() else {
                let _ = generation;
                state.phase = RECONNECT_STATE_SUSPENDED;
                state.reconnect_requested = true;
                self.inner.wake.notify_all();
                return;
            };
            if binding.generation != generation {
                state.current = Some(binding);
                return;
            }
            state.phase = RECONNECT_STATE_SUSPENDED;
            state.reconnect_requested = true;
            binding.connection
        };
        let _ = connection.close();
        self.reconnect_connection_lost(generation);
        self.inner.wake.notify_all();
    }

    fn connection_lost(&self, generation: u64) {
        let should_notify = {
            let mut state = self.inner.state.lock().expect("gateway runtime poisoned");
            if state.closing {
                false
            } else if state
                .current
                .as_ref()
                .is_some_and(|binding| binding.generation == generation)
            {
                state.current = None;
                state.phase = RECONNECT_STATE_SUSPENDED;
                state.reconnect_requested = true;
                true
            } else {
                false
            }
        };
        if should_notify {
            self.notify_connection_offline(generation);
            self.reconnect_connection_lost(generation);
            self.inner.wake.notify_all();
        }
    }

    fn connection_failed(&self, generation: u64, error: NetworkClientError) {
        if is_reconnectable_connection_error(&error) {
            return;
        }
        self.mark_generation_terminal(generation, error);
    }

    fn mark_generation_terminal(&self, generation: u64, error: NetworkClientError) {
        let connection = {
            let mut state = self.inner.state.lock().expect("gateway runtime poisoned");
            let Some(binding) = state.current.as_ref() else {
                return;
            };
            if state.closing || binding.generation != generation {
                return;
            }
            let connection = state
                .current
                .take()
                .expect("current binding should still exist");
            state.phase = RECONNECT_STATE_TERMINAL;
            state.reconnect_requested = false;
            connection.connection
        };

        self.notify_connection_offline(generation);
        self.reconnect_connection_failed(error);
        self.inner.wake.notify_all();
        let _ = connection.close();
    }

    pub(crate) fn request_reconnect(&self, generation: u64) {
        let (should_notify, connection_to_close) = {
            let mut state = self.inner.state.lock().expect("gateway runtime poisoned");
            if state.closing {
                (false, None)
            } else if state
                .current
                .as_ref()
                .is_some_and(|binding| binding.generation == generation)
            {
                let connection = state.current.take().map(|binding| binding.connection);
                state.phase = RECONNECT_STATE_SUSPENDED;
                state.reconnect_requested = true;
                (true, connection)
            } else if state.current.is_some() {
                // A request that belongs to an older physical connection must
                // not tear down or restart the current generation.
                (false, None)
            } else if state.phase == RECONNECT_STATE_RECONNECTING {
                // The supervisor may be between creating the replacement
                // socket and publishing its runtime binding. Do not cancel
                // that in-progress attempt because a waiter observed the
                // expected temporary absence of a binding.
                (false, None)
            } else {
                state.reconnect_requested = true;
                (true, None)
            }
        };
        if should_notify {
            self.notify_connection_offline(generation);
            self.reconnect_connection_lost(generation);
            self.inner.wake.notify_all();
            if let Some(connection) = connection_to_close {
                let _ = connection.close();
            }
        }
    }

    fn notify_session_terminal(&self, session_id: u64, error: NetworkClientError) {
        let handler = self
            .inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .session_terminal
            .clone();
        if let Some(handler) = handler {
            handler(session_id, error);
        }
    }

    fn notify_connection_online(&self, generation: u64) {
        let handler = self
            .inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .connection_online
            .clone();
        if let Some(handler) = handler {
            handler(generation);
        }
    }

    fn notify_connection_offline(&self, generation: u64) {
        let handler = self
            .inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .connection_offline
            .clone();
        if let Some(handler) = handler {
            handler(generation);
        }
    }

    fn notify_connection_recovering(&self, generation: u64, attempt: u64) {
        let handler = self
            .inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .connection_recovering
            .clone();
        if let Some(handler) = handler {
            handler(generation, attempt);
        }
    }

    fn notify_session_binding_ready(
        &self,
        logical_session_id: u64,
        generation: u64,
        session_id: u64,
    ) {
        let handler = self
            .inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .session_binding_ready
            .clone();
        if let Some(handler) = handler {
            handler(logical_session_id, generation, session_id);
        }
    }

    fn notify_logical_session_terminal(&self, logical_session_id: u64, error: NetworkClientError) {
        let handler = self
            .inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .logical_session_terminal
            .clone();
        if let Some(handler) = handler {
            handler(logical_session_id, error);
        }
    }

    pub(crate) fn runtime_snapshot(&self) -> RuntimeSnapshot {
        match self.inner.state.try_lock() {
            Ok(state) => RuntimeSnapshot::from_state(&state),
            Err(TryLockError::WouldBlock) => RuntimeSnapshot::default(),
            Err(TryLockError::Poisoned(error)) => RuntimeSnapshot::from_state(&error.into_inner()),
        }
    }

    pub(crate) fn connection_attempt_state(&self) -> (u64, bool) {
        let state = self.inner.state.lock().expect("gateway runtime poisoned");
        (
            state.attempt_count,
            state.phase == RECONNECT_STATE_RECONNECTING,
        )
    }

    pub(crate) fn connection_attempt_failure_after(
        &self,
        observed_attempt: u64,
        observed_attempt_active: bool,
    ) -> Option<NetworkClientError> {
        let state = self.inner.state.lock().expect("gateway runtime poisoned");
        state
            .last_attempt_failure
            .as_ref()
            .filter(|(attempt, _)| {
                *attempt > observed_attempt
                    || (observed_attempt_active && *attempt == observed_attempt)
            })
            .map(|(_, error)| error.clone())
    }

    pub fn close(&self) {
        let connection = {
            let mut state = self.inner.state.lock().expect("gateway runtime poisoned");
            if state.closing {
                return;
            }
            state.closing = true;
            state.phase = RECONNECT_STATE_CLOSING;
            state.reconnect_requested = false;
            state.current.take().map(|binding| binding.connection)
        };
        self.force_close_reconnect_sessions();
        self.inner.wake.notify_all();
        if let Some(connection) = connection {
            let _ = connection.close();
        }
    }
}

fn apply_session_handlers(
    connection: &Arc<GatewayConnection>,
    generation: u64,
    handlers: &RuntimeHandlers,
) {
    let raw_notice = handlers.session_notice.clone();
    let generation_notice = handlers.generation_session_notice.clone();
    connection.set_session_notice_handler(
        (raw_notice.is_some() || generation_notice.is_some()).then(|| {
            Arc::new(move |notice: SessionCloseNotice| {
                if let Some(handler) = &generation_notice {
                    handler(generation, notice.clone());
                }
                if let Some(handler) = &raw_notice {
                    handler(notice);
                }
            }) as Arc<dyn Fn(SessionCloseNotice) + Send + Sync>
        }),
    );

    let raw_data_changed = handlers.session_data_changed.clone();
    let generation_data_changed = handlers.generation_session_data_changed.clone();
    connection.set_session_data_changed_handler(
        (raw_data_changed.is_some() || generation_data_changed.is_some()).then(|| {
            Arc::new(
                move |notice: super::protocol_client::SessionDataChangedNotice| {
                    if let Some(handler) = &generation_data_changed {
                        handler(generation, notice.clone());
                    }
                    if let Some(handler) = &raw_data_changed {
                        handler(notice);
                    }
                },
            )
                as Arc<dyn Fn(super::protocol_client::SessionDataChangedNotice) + Send + Sync>
        }),
    );
}

#[derive(Debug, Default, Clone, Copy)]
pub(crate) struct RuntimeSnapshot {
    pub(crate) phase: u8,
    pub(crate) generation: u64,
    pub(crate) attempt_count: u64,
}

impl RuntimeSnapshot {
    fn from_state(state: &GatewayRuntimeState) -> Self {
        Self {
            phase: state.phase,
            generation: state
                .current
                .as_ref()
                .map(|binding| binding.generation)
                .unwrap_or(state.next_generation),
            attempt_count: state.attempt_count,
        }
    }
}

#[derive(Debug)]
pub(crate) struct ReconnectCoordinator {
    runtime: GatewayRuntime,
    sessions: Mutex<BTreeMap<u64, Weak<ReconnectSession>>>,
    next_session_key: AtomicU64,
    worker_started: AtomicBool,
    session_restore_requested: AtomicBool,
}

enum RecoveryWork {
    ReconnectEndpoint { generation: u64, attempt: u64 },
    RestoreSessions(RuntimeBinding),
}

impl ReconnectCoordinator {
    fn new(runtime: GatewayRuntime) -> Arc<Self> {
        Arc::new(Self {
            runtime,
            sessions: Mutex::new(BTreeMap::new()),
            next_session_key: AtomicU64::new(1),
            worker_started: AtomicBool::new(false),
            session_restore_requested: AtomicBool::new(false),
        })
    }

    fn register_session(
        self: &Arc<Self>,
        logical_session_id: u64,
        connection: Arc<GatewayConnection>,
        session_id: u64,
        credentials: AuthCredentials,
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

    fn start_worker(self: &Arc<Self>) -> Result<(), NetworkClientError> {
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

    fn run_worker(self: Arc<Self>) {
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

    fn next_work(&self) -> Option<RecoveryWork> {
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

    fn restore_requested_sessions(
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

    fn restore_sessions(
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

    fn worker_finished(&self) {
        self.worker_started.store(false, Ordering::Release);
    }

    fn has_open_sessions(&self) -> bool {
        self.session_list()
            .into_iter()
            .any(|session| !session.is_closed())
    }

    fn session_list(&self) -> Vec<Arc<ReconnectSession>> {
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

    fn unregister_session(&self, registration_key: u64) {
        self.sessions
            .lock()
            .expect("reconnect sessions poisoned")
            .remove(&registration_key);
        self.runtime.inner.wake.notify_all();
    }

    fn connection_lost(&self, generation: u64) {
        for session in self.session_list() {
            session.connection_lost(generation);
        }
    }

    fn mark_all_terminal(&self, error: NetworkClientError) {
        for session in self.session_list() {
            session.mark_terminal(error.clone());
        }
    }

    fn force_close_sessions(&self) {
        for session in self.session_list() {
            session.force_close_from_runtime();
        }
    }

    fn request_reconnect(&self, generation: u64) {
        self.runtime.request_reconnect(generation);
    }

    fn request_session_restore(&self) {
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

#[derive(Debug)]
pub(crate) struct ReconnectSession {
    coordinator: Arc<ReconnectCoordinator>,
    registration_key: u64,
    logical_session_id: u64,
    credentials: AuthCredentials,
    expected_metadata: SessionMetadata,
    state: Mutex<ReconnectSessionState>,
    wake: Condvar,
    blocked_io: AtomicU64,
}

#[derive(Debug)]
struct ReconnectSessionState {
    phase: u8,
    current: Option<SessionBinding>,
    last_session_id: u64,
    closing: bool,
    terminal_error: Option<NetworkClientError>,
    restore_requested: bool,
    restore_attempt: u64,
    last_restore_failure: Option<(u64, NetworkClientError)>,
}

impl ReconnectSession {
    fn restore_on(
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
            let session_id = match opener.open(&grant) {
                Ok(session_id) => session_id,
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

    fn connection_lost(&self, generation: u64) {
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

    pub(crate) fn binding_lost(&self, generation: u64) -> bool {
        {
            let mut state = self.state.lock().expect("reconnect state poisoned");
            if state.closing || state.terminal_error.is_some() {
                return false;
            }
            if !state
                .current
                .as_ref()
                .is_some_and(|binding| binding.generation == generation)
            {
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

    fn take_restore_request(&self) -> bool {
        let mut state = self.state.lock().expect("reconnect state poisoned");
        if state.closing || state.terminal_error.is_some() || !state.restore_requested {
            return false;
        }
        state.restore_requested = false;
        true
    }

    fn defer_restore(&self) {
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
            state = self.wake.wait(state).expect("reconnect state poisoned");
        }
    }

    pub(crate) fn wait_for_current_binding(
        &self,
        timeout: Duration,
    ) -> Result<SessionBinding, NetworkClientError> {
        let deadline = std::time::Instant::now() + timeout;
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

        state = self.state.lock().expect("reconnect state poisoned");
        loop {
            if state.closing {
                return Err(NetworkClientError::SessionUnavailable);
            }
            if let Some(error) = state.terminal_error.clone() {
                return Err(error);
            }
            if let Some(error) = runtime.connection_attempt_failure_after(
                observed_endpoint_attempt,
                observed_endpoint_attempt_active,
            ) {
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

            let remaining = deadline.saturating_duration_since(std::time::Instant::now());
            if remaining.is_zero() {
                return Err(NetworkClientError::SessionUnavailable);
            }
            let wait_duration = remaining.min(Duration::from_millis(25));
            let (next_state, wait_result) = self
                .wake
                .wait_timeout(state, wait_duration)
                .expect("reconnect state poisoned");
            if wait_result.timed_out() {
                if wait_duration >= remaining {
                    return Err(NetworkClientError::SessionUnavailable);
                }
            }
            state = next_state;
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

    fn force_close_from_runtime(&self) {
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

#[derive(Debug, Default)]
pub(crate) struct ReconnectSnapshot {
    pub(crate) phase: u8,
    pub(crate) generation: u64,
    pub(crate) attempt_count: u64,
    pub(crate) blocked_io: u64,
    pub(crate) session_id: u64,
    pub(crate) connection: Option<SessionBinding>,
    pub(crate) terminal_error: Option<NetworkClientError>,
}

impl ReconnectSnapshot {
    fn from_state(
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

fn is_reconnect_retryable(error: &NetworkClientError) -> bool {
    matches!(
        error,
        NetworkClientError::OpenRejected
            | NetworkClientError::SessionUnavailable
            | NetworkClientError::Transport(_)
    )
}

fn is_session_restore_retryable(error: &NetworkClientError) -> bool {
    matches!(
        error,
        NetworkClientError::UnauthorizedDisk { .. }
            | NetworkClientError::OpenRejected
            | NetworkClientError::SessionUnavailable
    )
}

fn is_reconnectable_connection_error(error: &NetworkClientError) -> bool {
    matches!(
        error,
        NetworkClientError::SessionUnavailable | NetworkClientError::Transport(_)
    )
}

fn close_recovered_session(connection: &Arc<GatewayConnection>, session_id: u64) {
    if connection.is_connected() && connection.is_session_active(session_id) {
        let _ = connection.send_session_close_notice(SessionCloseNotice {
            session_id,
            reason_code: SESSION_CLOSE_REASON_NORMAL_CLOSE,
        });
        connection.clear_session(session_id);
    }
}

#[cfg(test)]
mod tests {
    use super::GatewayConnection;
    use super::GatewayRuntime;
    use super::RECONNECT_STATE_ONLINE;
    use super::RECONNECT_STATE_TERMINAL;
    use crate::error::NetworkClientError;
    use crate::hello_client::expect_client_hello;
    use crate::protocol_client::ProtocolClientError;
    use std::net::TcpListener;
    use std::sync::Arc;
    use std::sync::Barrier;
    use std::sync::atomic::AtomicBool;
    use std::sync::atomic::AtomicUsize;
    use std::sync::atomic::Ordering;
    use std::thread;
    use std::time::Duration;

    #[test]
    fn gateway_runtime_serializes_control_operations() {
        let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
        let runtime = GatewayRuntime::new(connection);
        let barrier = Arc::new(Barrier::new(3));
        let active = Arc::new(AtomicUsize::new(0));
        let maximum = Arc::new(AtomicUsize::new(0));
        let mut workers = Vec::new();

        for _ in 0..2 {
            let barrier = Arc::clone(&barrier);
            let active = Arc::clone(&active);
            let maximum = Arc::clone(&maximum);
            let runtime = runtime.clone();
            workers.push(thread::spawn(move || {
                barrier.wait();
                runtime.run_control(|| {
                    let current = active.fetch_add(1, Ordering::AcqRel) + 1;
                    maximum.fetch_max(current, Ordering::AcqRel);
                    thread::sleep(Duration::from_millis(20));
                    active.fetch_sub(1, Ordering::AcqRel);
                });
            }));
        }

        barrier.wait();
        for worker in workers {
            worker.join().expect("control worker should join");
        }
        assert_eq!(maximum.load(Ordering::Acquire), 1);
        runtime.close();
    }

    #[test]
    fn gateway_runtime_reuses_one_logical_session_coordinator() {
        let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
        let runtime = GatewayRuntime::new(connection);

        let first = runtime.ensure_reconnect_coordinator();
        let second = runtime.ensure_reconnect_coordinator();

        assert!(Arc::ptr_eq(&first, &second));
        runtime.close();
    }

    #[test]
    fn stale_generation_reconnect_request_does_not_restart_current_connection() {
        let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
        let runtime = GatewayRuntime::new(connection);

        runtime.request_reconnect(2);

        let snapshot = runtime.runtime_snapshot();
        assert_eq!(snapshot.phase, RECONNECT_STATE_ONLINE);
        assert_eq!(snapshot.generation, 1);
        assert_eq!(snapshot.attempt_count, 0);
        runtime.close();
    }

    #[test]
    fn protocol_disconnect_marks_runtime_terminal_instead_of_reconnecting() {
        let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
        let runtime = GatewayRuntime::new(connection);

        runtime.connection_failed(
            1,
            NetworkClientError::Protocol(ProtocolClientError::InvalidBody("probe")),
        );

        let snapshot = runtime.runtime_snapshot();
        assert_eq!(snapshot.phase, RECONNECT_STATE_TERMINAL);
        assert_eq!(snapshot.attempt_count, 0);
        runtime.close();
    }

    #[test]
    fn wait_for_connection_is_woken_when_replacement_is_published() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let server_url = format!(
            "zydn://{}",
            listener
                .local_addr()
                .expect("listener address should exist")
        );
        let stop = Arc::new(AtomicBool::new(false));
        let server_stop = Arc::clone(&stop);
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("replacement should connect");
            expect_client_hello(&mut stream);
            while !server_stop.load(Ordering::Acquire) {
                thread::sleep(Duration::from_millis(1));
            }
        });

        let initial = GatewayConnection::new_test_plaintext(&server_url);
        let runtime = GatewayRuntime::new(initial);
        let waiter_runtime = runtime.clone();
        let waiter =
            thread::spawn(move || waiter_runtime.wait_for_connection(Duration::from_secs(1)));
        thread::sleep(Duration::from_millis(20));

        let replacement = GatewayConnection::new_test_plaintext(&server_url);
        runtime
            .connect_replacement(replacement.clone(), 2)
            .expect("replacement connection should publish");

        let connected = waiter
            .join()
            .expect("connection waiter should join")
            .expect("connection waiter should be woken");
        assert!(Arc::ptr_eq(&connected, &replacement));

        runtime.close();
        stop.store(true, Ordering::Release);
        server.join().expect("server should join");
    }
}
