use std::collections::HashMap;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::time::Duration;
use std::time::Instant;

use network_core::client::GatewayConnection;
use network_core::client::GatewayRuntime;
use network_core::client::NetworkClientError;
use network_core::config::ServerUrl;

use super::pending_events::PendingNetworkSignals;

const CONNECTION_ACQUIRE_WAIT_TIMEOUT: Duration = Duration::from_secs(5);

#[derive(Debug, Default)]
pub struct ConnectionPool {
    entries: HashMap<String, Arc<ConnectionEntry>>,
}

#[derive(Debug)]
enum ConnectionEntryState {
    Empty,
    Connecting(ConnectionBinding),
    Ready(ConnectionBinding),
}

#[derive(Debug, Clone)]
struct ConnectionBinding {
    connection: Arc<GatewayConnection>,
    runtime: GatewayRuntime,
}

#[derive(Debug)]
struct ConnectionEntry {
    state: Mutex<ConnectionEntryState>,
    state_changed: Condvar,
    closing: AtomicBool,
}

#[derive(Debug)]
pub(crate) enum ConnectionAcquireAction {
    Ready(Arc<GatewayConnection>),
    Connect(ConnectionConnectAction),
    Wait(ConnectionWaitAction),
}

#[derive(Debug)]
pub(crate) struct ConnectionConnectAction {
    binding: ConnectionBinding,
    entry: Arc<ConnectionEntry>,
}

#[derive(Debug)]
pub(crate) struct ConnectionWaitAction {
    entry: Arc<ConnectionEntry>,
    runtime: Option<GatewayRuntime>,
}

impl ConnectionConnectAction {
    pub(crate) fn connect(self) -> Result<Arc<GatewayConnection>, NetworkClientError> {
        let result = self.binding.connection.connect();
        self.entry.finish_connect(self.binding, result)
    }
}

impl ConnectionWaitAction {
    pub(crate) fn wait(self) -> Option<Arc<GatewayConnection>> {
        if let Some(runtime) = self.runtime {
            let connection = runtime.wait_for_connection(CONNECTION_ACQUIRE_WAIT_TIMEOUT)?;
            self.entry
                .promote_runtime_connection(runtime, Arc::clone(&connection));
            return Some(connection);
        }
        self.entry.wait_until_ready(CONNECTION_ACQUIRE_WAIT_TIMEOUT)
    }
}

impl ConnectionEntry {
    fn new() -> Self {
        Self {
            state: Mutex::new(ConnectionEntryState::Empty),
            state_changed: Condvar::new(),
            closing: AtomicBool::new(false),
        }
    }

    fn begin_acquire(
        self: &Arc<Self>,
        server_url: &ServerUrl,
        signals: &PendingNetworkSignals,
    ) -> ConnectionAcquireAction {
        let mut state = self
            .state
            .lock()
            .expect("connection entry state should not be poisoned");

        loop {
            match &*state {
                ConnectionEntryState::Ready(binding) if binding.connection.is_connected() => {
                    return ConnectionAcquireAction::Ready(Arc::clone(&binding.connection));
                }
                ConnectionEntryState::Ready(binding) => {
                    if let Some(connection) = binding.runtime.connection() {
                        let promoted = ConnectionBinding {
                            connection: Arc::clone(&connection),
                            runtime: binding.runtime.clone(),
                        };
                        *state = ConnectionEntryState::Ready(promoted);
                        return ConnectionAcquireAction::Ready(connection);
                    }
                    if binding.runtime.is_recovering() {
                        return ConnectionAcquireAction::Wait(ConnectionWaitAction {
                            entry: Arc::clone(self),
                            runtime: Some(binding.runtime.clone()),
                        });
                    }
                    *state = ConnectionEntryState::Empty;
                }
                ConnectionEntryState::Connecting(_) => {
                    return ConnectionAcquireAction::Wait(ConnectionWaitAction {
                        entry: Arc::clone(self),
                        runtime: None,
                    });
                }
                ConnectionEntryState::Empty => {
                    let connection = GatewayConnection::new(server_url.clone());
                    let runtime = GatewayRuntime::new(Arc::clone(&connection));
                    runtime.set_session_notice_handler(Some(
                        signals.session_notice_handler(server_url.as_str()),
                    ));
                    runtime.set_session_data_changed_handler(Some(
                        signals.session_data_changed_handler(server_url.as_str()),
                    ));
                    runtime.set_session_terminal_handler(Some(
                        signals.session_terminal_handler(server_url.as_str()),
                    ));
                    runtime.set_disconnect_handler(Some(
                        signals.disconnect_handler(server_url.as_str()),
                    ));
                    let binding = ConnectionBinding {
                        connection,
                        runtime,
                    };
                    *state = ConnectionEntryState::Connecting(binding.clone());
                    return ConnectionAcquireAction::Connect(ConnectionConnectAction {
                        binding,
                        entry: Arc::clone(self),
                    });
                }
            }
        }
    }

    fn finish_connect(
        &self,
        binding: ConnectionBinding,
        result: Result<(), NetworkClientError>,
    ) -> Result<Arc<GatewayConnection>, NetworkClientError> {
        let mut state = self
            .state
            .lock()
            .expect("connection entry state should not be poisoned");

        if self.closing.load(Ordering::Acquire) {
            let _ = binding.connection.close();
            *state = ConnectionEntryState::Empty;
            self.state_changed.notify_all();
            return Err(NetworkClientError::SessionUnavailable);
        }

        match result {
            Ok(()) => {
                *state = ConnectionEntryState::Ready(binding.clone());
                self.state_changed.notify_all();
                Ok(binding.connection)
            }
            Err(error) => {
                *state = ConnectionEntryState::Empty;
                self.state_changed.notify_all();
                Err(error)
            }
        }
    }

    fn wait_until_ready(&self, timeout: Duration) -> Option<Arc<GatewayConnection>> {
        let deadline = Instant::now() + timeout;
        let mut state = self
            .state
            .lock()
            .expect("connection entry state should not be poisoned");

        loop {
            match &*state {
                ConnectionEntryState::Ready(binding) if binding.connection.is_connected() => {
                    return Some(Arc::clone(&binding.connection));
                }
                ConnectionEntryState::Ready(binding) => {
                    if let Some(connection) = binding.runtime.connection() {
                        return Some(connection);
                    }
                    *state = ConnectionEntryState::Empty;
                    return None;
                }
                ConnectionEntryState::Empty => {
                    return None;
                }
                ConnectionEntryState::Connecting(_) => {
                    let remaining = deadline.saturating_duration_since(Instant::now());
                    if remaining.is_zero() {
                        return None;
                    }
                    let (next_state, wait_result) = self
                        .state_changed
                        .wait_timeout(state, remaining)
                        .expect("connection entry state should not be poisoned");
                    if wait_result.timed_out() {
                        return None;
                    }
                    state = next_state;
                }
            }
        }
    }

    fn release_after_session_close(&self) -> bool {
        let connection = {
            let state = self
                .state
                .lock()
                .expect("connection entry state should not be poisoned");
            match &*state {
                ConnectionEntryState::Ready(binding) => Arc::clone(&binding.connection),
                ConnectionEntryState::Empty => return true,
                ConnectionEntryState::Connecting(_) => return false,
            }
        };

        if connection.should_close_after_session_close() {
            let _ = connection.close();
        }

        self.clear_if_disconnected(&connection)
    }

    fn cleanup_if_idle(&self) -> bool {
        let connection = {
            let state = self
                .state
                .lock()
                .expect("connection entry state should not be poisoned");
            match &*state {
                ConnectionEntryState::Ready(binding) => Arc::clone(&binding.connection),
                ConnectionEntryState::Empty => return true,
                ConnectionEntryState::Connecting(_) => return false,
            }
        };

        if connection.should_close_after_session_close() {
            let _ = connection.close();
        }

        self.clear_if_disconnected(&connection)
    }

    fn clear_if_disconnected(&self, expected_connection: &Arc<GatewayConnection>) -> bool {
        let mut state = self
            .state
            .lock()
            .expect("connection entry state should not be poisoned");

        match &*state {
            ConnectionEntryState::Ready(binding)
                if Arc::ptr_eq(&binding.connection, expected_connection)
                    && !binding.connection.is_connected()
                    && !binding.runtime.has_auto_reconnect_sessions() =>
            {
                *state = ConnectionEntryState::Empty;
                true
            }
            ConnectionEntryState::Empty => true,
            _ => false,
        }
    }

    fn promote_runtime_connection(
        &self,
        runtime: GatewayRuntime,
        connection: Arc<GatewayConnection>,
    ) {
        let mut state = self
            .state
            .lock()
            .expect("connection entry state should not be poisoned");
        if let ConnectionEntryState::Ready(binding) = &*state
            && binding.runtime.same_instance(&runtime)
        {
            *state = ConnectionEntryState::Ready(ConnectionBinding {
                connection,
                runtime,
            });
            self.state_changed.notify_all();
        }
    }

    fn begin_shutdown(&self) -> Option<(GatewayRuntime, Arc<GatewayConnection>)> {
        self.closing.store(true, Ordering::Release);
        let binding = {
            let mut state = self
                .state
                .lock()
                .expect("connection entry state should not be poisoned");
            match std::mem::replace(&mut *state, ConnectionEntryState::Empty) {
                ConnectionEntryState::Empty => None,
                ConnectionEntryState::Connecting(binding)
                | ConnectionEntryState::Ready(binding) => Some(binding),
            }
        };
        self.state_changed.notify_all();
        binding.map(|binding| (binding.runtime, binding.connection))
    }
}

impl ConnectionPool {
    pub fn begin_acquire_connection(
        &mut self,
        server_url: &ServerUrl,
        signals: &PendingNetworkSignals,
    ) -> Result<ConnectionAcquireAction, NetworkClientError> {
        let entry = match self.entries.get(server_url.as_str()) {
            Some(entry) => Arc::clone(entry),
            None => {
                let entry = Arc::new(ConnectionEntry::new());
                self.entries
                    .insert(server_url.to_string(), Arc::clone(&entry));
                entry
            }
        };

        Ok(entry.begin_acquire(server_url, signals))
    }

    pub fn release_connection_after_session_close(&mut self, server_url: &str) {
        let should_remove = self
            .entries
            .get(server_url)
            .map(|entry| entry.release_after_session_close())
            .unwrap_or(false);

        if should_remove {
            self.entries.remove(server_url);
        }
    }

    pub fn cleanup_connection_if_idle(&mut self, server_url: &str) {
        let should_remove = self
            .entries
            .get(server_url)
            .map(|entry| entry.cleanup_if_idle())
            .unwrap_or(false);

        if should_remove {
            self.entries.remove(server_url);
        }
    }

    pub fn runtime_for_connection(
        &self,
        server_url: &str,
        expected_connection: &Arc<GatewayConnection>,
    ) -> Option<GatewayRuntime> {
        let entry = self.entries.get(server_url)?;
        let state = entry
            .state
            .lock()
            .expect("connection entry state should not be poisoned");
        match &*state {
            ConnectionEntryState::Connecting(binding) | ConnectionEntryState::Ready(binding)
                if Arc::ptr_eq(&binding.connection, expected_connection) =>
            {
                Some(binding.runtime.clone())
            }
            ConnectionEntryState::Empty
            | ConnectionEntryState::Connecting(_)
            | ConnectionEntryState::Ready(_) => None,
        }
    }

    pub(super) fn shutdown(&mut self) -> Vec<(GatewayRuntime, Arc<GatewayConnection>)> {
        let entries = std::mem::take(&mut self.entries);
        entries
            .into_values()
            .filter_map(|entry| entry.begin_shutdown())
            .collect()
    }
}

#[cfg(test)]
mod tests {
    use std::time::Duration;

    use network_core::config::ServerUrl;

    use super::ConnectionAcquireAction;
    use super::ConnectionEntry;
    use super::ConnectionPool;
    use crate::state::network_client::pending_events::PendingNetworkSignals;

    #[test]
    fn begin_acquire_gates_same_server_and_allows_other_servers() {
        let mut pool = ConnectionPool::default();
        let signals = PendingNetworkSignals::default();

        let first_url = ServerUrl::parse("zydn://127.0.0.1:9736").unwrap();
        let third_url = ServerUrl::parse("zydn://192.168.1.10:9736").unwrap();
        let first = pool.begin_acquire_connection(&first_url, &signals);
        let second = pool.begin_acquire_connection(&first_url, &signals);
        let third = pool.begin_acquire_connection(&third_url, &signals);

        assert!(matches!(first, Ok(ConnectionAcquireAction::Connect(_))));
        assert!(matches!(second, Ok(ConnectionAcquireAction::Wait(_))));
        assert!(matches!(third, Ok(ConnectionAcquireAction::Connect(_))));
    }

    #[test]
    fn begin_acquire_uses_scheme_as_part_of_connection_key() {
        let mut pool = ConnectionPool::default();
        let signals = PendingNetworkSignals::default();

        let plain = ServerUrl::parse("zydn://127.0.0.1:9736").unwrap();
        let tls = ServerUrl::parse("zydns://127.0.0.1:9736").unwrap();
        let first = pool.begin_acquire_connection(&plain, &signals);
        let second = pool.begin_acquire_connection(&tls, &signals);

        assert!(matches!(first, Ok(ConnectionAcquireAction::Connect(_))));
        assert!(matches!(second, Ok(ConnectionAcquireAction::Connect(_))));
    }

    #[test]
    fn waiting_for_a_connection_is_bounded() {
        let entry = std::sync::Arc::new(ConnectionEntry::new());
        let signals = PendingNetworkSignals::default();
        let server_url = ServerUrl::parse("zydn://127.0.0.1:9736").unwrap();
        assert!(matches!(
            entry.begin_acquire(&server_url, &signals),
            ConnectionAcquireAction::Connect(_)
        ));
        let started = std::time::Instant::now();

        assert!(entry.wait_until_ready(Duration::from_millis(10)).is_none());
        assert!(started.elapsed() < Duration::from_secs(1));
    }
}
