use std::collections::HashMap;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;

use network_core::client::GatewayConnection;
use network_core::client::NetworkClientError;
use network_core::config::NetworkConnectionConfig;
use network_core::transport::TransportEndpoint;

use super::pending_events::PendingNetworkSignals;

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
    require_tls: bool,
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
        self.entry.wait_until_ready()
    }
}

impl ConnectionEntry {
    fn new(require_tls: bool) -> Self {
        Self {
            require_tls,
            state: Mutex::new(ConnectionEntryState::Empty),
            state_changed: Condvar::new(),
        }
    }

    fn begin_acquire(
        self: &Arc<Self>,
        server_addr: &str,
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
                    let connection = GatewayConnection::new_with_config(
                        TransportEndpoint::new(server_addr.to_string()),
                        NetworkConnectionConfig {
                            require_tls: self.require_tls,
                        },
                    );
                    connection.set_session_notice_handler(Some(
                        signals.session_notice_handler(server_addr),
                    ));
                    connection.set_session_data_changed_handler(Some(
                        signals.session_data_changed_handler(server_addr),
                    ));
                    connection
                        .set_disconnect_handler(Some(signals.disconnect_handler(server_addr)));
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

    fn wait_until_ready(&self) -> Option<Arc<GatewayConnection>> {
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
                    state = self
                        .state_changed
                        .wait(state)
                        .expect("connection entry state should not be poisoned");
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
        server_addr: &str,
        require_tls: bool,
        signals: &PendingNetworkSignals,
    ) -> Result<ConnectionAcquireAction, NetworkClientError> {
        let entry = match self.entries.get(server_addr) {
            Some(entry) => {
                if entry.require_tls != require_tls {
                    return Err(NetworkClientError::Transport(format!(
                        "server-tls-policy-conflict: server_addr={server_addr} existing_require_tls={} requested_require_tls={require_tls}",
                        entry.require_tls
                    )));
                }
                Arc::clone(entry)
            }
            None => {
                let entry = Arc::new(ConnectionEntry::new(require_tls));
                self.entries
                    .insert(server_addr.to_string(), Arc::clone(&entry));
                entry
            }
        };

        Ok(entry.begin_acquire(server_addr, signals))
    }

    pub fn release_connection_after_session_close(&mut self, server_addr: &str) {
        let should_remove = self
            .entries
            .get(server_addr)
            .map(|entry| entry.release_after_session_close())
            .unwrap_or(false);

        if should_remove {
            self.entries.remove(server_addr);
        }
    }

    pub fn cleanup_connection_if_idle(&mut self, server_addr: &str) {
        let should_remove = self
            .entries
            .get(server_addr)
            .map(|entry| entry.cleanup_if_idle())
            .unwrap_or(false);

        if should_remove {
            self.entries.remove(server_addr);
        }
    }
}

#[cfg(test)]
mod tests {
    use network_core::client::NetworkClientError;

    use super::ConnectionAcquireAction;
    use super::ConnectionPool;
    use crate::state::network_client::pending_events::PendingNetworkSignals;

    #[test]
    fn begin_acquire_gates_same_server_and_allows_other_servers() {
        let mut pool = ConnectionPool::default();
        let signals = PendingNetworkSignals::default();

        let first = pool.begin_acquire_connection("127.0.0.1:9736", true, &signals);
        let second = pool.begin_acquire_connection("127.0.0.1:9736", true, &signals);
        let third = pool.begin_acquire_connection("192.168.1.10:9736", true, &signals);

        assert!(matches!(first, Ok(ConnectionAcquireAction::Connect(_))));
        assert!(matches!(second, Ok(ConnectionAcquireAction::Wait(_))));
        assert!(matches!(third, Ok(ConnectionAcquireAction::Connect(_))));
    }

    #[test]
    fn begin_acquire_rejects_mixed_require_tls_for_same_server() {
        let mut pool = ConnectionPool::default();
        let signals = PendingNetworkSignals::default();

        let first = pool.begin_acquire_connection("127.0.0.1:9736", true, &signals);
        let second = pool.begin_acquire_connection("127.0.0.1:9736", false, &signals);

        assert!(matches!(first, Ok(ConnectionAcquireAction::Connect(_))));
        assert!(matches!(second, Err(NetworkClientError::Transport(message)) if message.contains("server-tls-policy-conflict")));
    }
}
