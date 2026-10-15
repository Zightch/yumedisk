//! `GatewayRuntime` owns exactly one physical connection generation for an
//! endpoint: the live connection, its generation counter, waiters and teardown.

use std::fmt;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::Weak;
use std::time::Duration;

use crate::error::NetworkClientError;
use crate::gateway_connection::GatewayConnection;
use crate::server_url::ServerUrl;

use super::RECONNECT_STATE_CLOSING;
use super::RECONNECT_STATE_ONLINE;
use super::RECONNECT_STATE_RECONNECTING;
use super::RECONNECT_STATE_SUSPENDED;
use super::RECONNECT_STATE_TERMINAL;
use super::coordinator::ReconnectCoordinator;
use super::handlers::RuntimeHandlers;
use super::handlers::apply_session_handlers;
use super::session::is_reconnectable_connection_error;

#[derive(Clone)]
pub struct GatewayRuntime {
    pub(super) inner: Arc<GatewayRuntimeInner>,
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

pub(super) struct GatewayRuntimeInner {
    pub(super) server_url: ServerUrl,
    pub(super) state: Mutex<GatewayRuntimeState>,
    pub(super) wake: Condvar,
    pub(super) control_lane: Mutex<()>,
    pub(super) reconnect_coordinator: Mutex<Option<Weak<ReconnectCoordinator>>>,
    pub(super) handlers: Mutex<RuntimeHandlers>,
}

pub(super) struct GatewayRuntimeState {
    pub(super) phase: u8,
    pub(super) current: Option<RuntimeBinding>,
    pub(super) next_generation: u64,
    pub(super) reconnect_requested: bool,
    pub(super) closing: bool,
    pub(super) attempt_count: u64,
    pub(super) last_attempt_failure: Option<(u64, NetworkClientError)>,
}

#[derive(Clone)]
pub(super) struct RuntimeBinding {
    pub(super) connection: Arc<GatewayConnection>,
    pub(super) generation: u64,
}

#[derive(Debug, Default, Clone, Copy)]
pub(crate) struct RuntimeSnapshot {
    pub(crate) phase: u8,
    pub(crate) generation: u64,
    pub(crate) attempt_count: u64,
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

    pub(super) fn reconnect_coordinator(&self) -> Option<Arc<ReconnectCoordinator>> {
        self.inner
            .reconnect_coordinator
            .lock()
            .expect("gateway reconnect coordinator poisoned")
            .as_ref()
            .and_then(Weak::upgrade)
    }

    pub(super) fn force_close_reconnect_sessions(&self) {
        if let Some(coordinator) = self.reconnect_coordinator() {
            coordinator.force_close_sessions();
        }
    }

    pub(super) fn reconnect_connection_lost(&self, generation: u64) {
        if let Some(coordinator) = self.reconnect_coordinator() {
            coordinator.connection_lost(generation);
        }
    }

    pub(super) fn reconnect_connection_failed(&self, error: NetworkClientError) {
        if let Some(coordinator) = self.reconnect_coordinator() {
            coordinator.mark_all_terminal(error);
        }
    }

    pub(super) fn install_disconnect_handler(
        &self,
        connection: &Arc<GatewayConnection>,
        generation: u64,
    ) {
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

    pub(super) fn configure_connection(
        &self,
        connection: &Arc<GatewayConnection>,
        generation: u64,
    ) {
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

    pub(super) fn apply_handlers_to_live_connections(&self) {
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

    pub(super) fn connect_replacement(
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

    pub(super) fn candidate_is_current(
        &self,
        connection: &Arc<GatewayConnection>,
        generation: u64,
    ) -> bool {
        let state = self.inner.state.lock().expect("gateway runtime poisoned");
        !state.closing
            && state.current.as_ref().is_some_and(|binding| {
                binding.generation == generation && Arc::ptr_eq(&binding.connection, connection)
            })
            && connection.is_connected()
    }

    pub(super) fn wait_on_current(&self, timeout: Duration) -> Result<(), NetworkClientError> {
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

    pub(super) fn wait_before_retry(&self, timeout: Duration) -> bool {
        let state = self.inner.state.lock().expect("gateway runtime poisoned");
        let (state, _) = self
            .inner
            .wake
            .wait_timeout(state, timeout)
            .expect("gateway runtime poisoned");
        !state.closing
    }

    pub(super) fn drop_current_connection(
        &self,
        generation: u64,
        failure: Option<NetworkClientError>,
    ) {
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

    pub(super) fn connection_lost(&self, generation: u64) {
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

    pub(super) fn connection_failed(&self, generation: u64, error: NetworkClientError) {
        if is_reconnectable_connection_error(&error) {
            return;
        }
        self.mark_generation_terminal(generation, error);
    }

    pub(super) fn mark_generation_terminal(&self, generation: u64, error: NetworkClientError) {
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

impl RuntimeSnapshot {
    pub(super) fn from_state(state: &GatewayRuntimeState) -> Self {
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
