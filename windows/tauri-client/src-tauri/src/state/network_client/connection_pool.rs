use std::collections::HashMap;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::TryLockError;
use std::time::Duration;
use std::time::Instant;

use network_core::client::GatewayConnection;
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
    Connecting,
    Ready(Arc<GatewayConnection>),
}

#[derive(Debug)]
struct ConnectionEntry {
    state: Mutex<ConnectionEntryState>,
    state_changed: Condvar,
}

#[derive(Debug)]
pub(crate) enum ConnectionAcquireAction {
    Ready(Arc<GatewayConnection>),
    Connect(ConnectionConnectAction),
    Wait(ConnectionWaitAction),
}

#[derive(Debug)]
pub(crate) struct ConnectionConnectAction {
    connection: Arc<GatewayConnection>,
    entry: Arc<ConnectionEntry>,
}

#[derive(Debug)]
pub(crate) struct ConnectionWaitAction {
    entry: Arc<ConnectionEntry>,
}

impl ConnectionConnectAction {
    pub(crate) fn connect(self) -> Result<Arc<GatewayConnection>, NetworkClientError> {
        let result = self.connection.connect();
        self.entry
            .finish_connect(Arc::clone(&self.connection), result)
    }
}

impl ConnectionWaitAction {
    pub(crate) fn wait(self) -> Option<Arc<GatewayConnection>> {
        self.entry.wait_until_ready(CONNECTION_ACQUIRE_WAIT_TIMEOUT)
    }
}

impl ConnectionEntry {
    fn new() -> Self {
        Self {
            state: Mutex::new(ConnectionEntryState::Empty),
            state_changed: Condvar::new(),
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
                ConnectionEntryState::Ready(connection) if connection.is_connected() => {
                    return ConnectionAcquireAction::Ready(Arc::clone(connection));
                }
                ConnectionEntryState::Ready(_) => {
                    *state = ConnectionEntryState::Empty;
                }
                ConnectionEntryState::Connecting => {
                    return ConnectionAcquireAction::Wait(ConnectionWaitAction {
                        entry: Arc::clone(self),
                    });
                }
                ConnectionEntryState::Empty => {
                    let connection = GatewayConnection::new(server_url.clone());
                    connection.set_session_notice_handler(Some(
                        signals.session_notice_handler(server_url.as_str()),
                    ));
                    connection.set_session_data_changed_handler(Some(
                        signals.session_data_changed_handler(server_url.as_str()),
                    ));
                    connection.set_disconnect_handler(Some(
                        signals.disconnect_handler(server_url.as_str()),
                    ));
                    connection.set_disconnect_observer(Some(Arc::new(
                        yddr_product::record_network_disconnect,
                    )));
                    *state = ConnectionEntryState::Connecting;
                    return ConnectionAcquireAction::Connect(ConnectionConnectAction {
                        connection,
                        entry: Arc::clone(self),
                    });
                }
            }
        }
    }

    fn finish_connect(
        &self,
        connection: Arc<GatewayConnection>,
        result: Result<(), NetworkClientError>,
    ) -> Result<Arc<GatewayConnection>, NetworkClientError> {
        let mut state = self
            .state
            .lock()
            .expect("connection entry state should not be poisoned");

        match result {
            Ok(()) => {
                *state = ConnectionEntryState::Ready(Arc::clone(&connection));
                self.state_changed.notify_all();
                Ok(connection)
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
                ConnectionEntryState::Ready(connection) if connection.is_connected() => {
                    return Some(Arc::clone(connection));
                }
                ConnectionEntryState::Ready(_) => {
                    *state = ConnectionEntryState::Empty;
                    return None;
                }
                ConnectionEntryState::Empty => {
                    return None;
                }
                ConnectionEntryState::Connecting => {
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
                ConnectionEntryState::Ready(connection) => Arc::clone(connection),
                ConnectionEntryState::Empty => return true,
                ConnectionEntryState::Connecting => return false,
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
                ConnectionEntryState::Ready(connection) => Arc::clone(connection),
                ConnectionEntryState::Empty => return true,
                ConnectionEntryState::Connecting => return false,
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
            ConnectionEntryState::Ready(connection)
                if Arc::ptr_eq(connection, expected_connection) && !connection.is_connected() =>
            {
                *state = ConnectionEntryState::Empty;
                true
            }
            ConnectionEntryState::Empty => true,
            _ => false,
        }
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

    pub(super) fn try_diagnostic_counts(&self) -> Option<(usize, usize)> {
        let mut connected = 0usize;
        for entry in self.entries.values() {
            let state = match entry.state.try_lock() {
                Ok(state) => state,
                Err(TryLockError::WouldBlock) => return None,
                Err(TryLockError::Poisoned(error)) => error.into_inner(),
            };
            if matches!(&*state, ConnectionEntryState::Ready(connection) if connection.is_connected())
            {
                connected = connected.saturating_add(1);
            }
        }
        Some((self.entries.len(), connected))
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
