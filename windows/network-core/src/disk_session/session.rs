//! Construction, lifecycle state, usability checks, teardown and the binding
//! a disk session currently reads through.

use std::sync::Arc;
use std::sync::Mutex;
use std::sync::TryLockError;
use std::sync::atomic::AtomicU8;
use std::sync::atomic::Ordering;
use std::time::Duration;

use crate::connection_authenticator::AuthCredentials;
use crate::diagnostics::DiskSessionDiagnosticSnapshot;
use crate::diagnostics::error_kind;
use crate::error::NetworkClientError;
use crate::gateway_connection::GatewayConnection;
use crate::protocol_client::SESSION_CLOSE_REASON_NORMAL_CLOSE;
use crate::protocol_client::SessionCloseNotice;
use crate::reconnectable_session::GatewayRuntime;
use crate::reconnectable_session::RECONNECT_STATE_CLOSING;
use crate::reconnectable_session::RECONNECT_STATE_TERMINAL;
use crate::reconnectable_session::SessionBinding;
use crate::runtime_config::NetworkRuntimeConfig;
use crate::runtime_config::NetworkRuntimeConfigHandle;
use crate::session_describer::SessionMetadata;

use super::CompactContextCache;
use super::DiskSession;
use super::DiskSessionLifecycle;
use super::IoGate;
use super::STATE_CLOSED;
use super::STATE_CLOSING;
use super::STATE_OPEN;
use super::fill_terminal_snapshot;

impl DiskSession {
    pub fn new(
        connection: Arc<GatewayConnection>,
        session_id: u64,
        runtime_config: NetworkRuntimeConfigHandle,
    ) -> Result<Self, NetworkClientError> {
        if session_id == 0 {
            return Err(NetworkClientError::InvalidArgument("session_id"));
        }
        if !connection.is_session_active(session_id) {
            return Err(NetworkClientError::InvalidState("session_id"));
        }

        Ok(Self {
            initial_connection: connection,
            initial_session_id: session_id,
            lifecycle: Arc::new(DiskSessionLifecycle {
                terminal_error: Mutex::new(None),
                state: AtomicU8::new(STATE_OPEN),
                terminal_handler: Mutex::new(None),
            }),
            runtime_config,
            reconnect: None,
            compact_context: Arc::new(CompactContextCache::new()),
            io_gate: Arc::new(IoGate::default()),
        })
    }

    pub fn new_with_auto_reconnect(
        connection: Arc<GatewayConnection>,
        session_id: u64,
        runtime_config: NetworkRuntimeConfigHandle,
        credentials: AuthCredentials,
        compact_versions: Vec<u16>,
        expected_metadata: SessionMetadata,
    ) -> Result<Self, NetworkClientError> {
        let runtime = GatewayRuntime::new(connection.clone());
        Self::new_with_auto_reconnect_in_runtime(
            connection,
            session_id,
            runtime_config,
            credentials,
            compact_versions,
            expected_metadata,
            runtime,
        )
    }

    pub fn new_with_auto_reconnect_in_runtime(
        connection: Arc<GatewayConnection>,
        session_id: u64,
        runtime_config: NetworkRuntimeConfigHandle,
        credentials: AuthCredentials,
        compact_versions: Vec<u16>,
        expected_metadata: SessionMetadata,
        runtime: GatewayRuntime,
    ) -> Result<Self, NetworkClientError> {
        Self::new_with_auto_reconnect_in_runtime_for_logical_id(
            session_id,
            connection,
            session_id,
            runtime_config,
            credentials,
            compact_versions,
            expected_metadata,
            runtime,
        )
    }

    pub(crate) fn new_with_auto_reconnect_in_runtime_for_logical_id(
        logical_session_id: u64,
        connection: Arc<GatewayConnection>,
        session_id: u64,
        runtime_config: NetworkRuntimeConfigHandle,
        credentials: AuthCredentials,
        compact_versions: Vec<u16>,
        expected_metadata: SessionMetadata,
        runtime: GatewayRuntime,
    ) -> Result<Self, NetworkClientError> {
        if session_id == 0 {
            return Err(NetworkClientError::InvalidArgument("session_id"));
        }
        if !connection.is_session_active(session_id) {
            return Err(NetworkClientError::InvalidState("session_id"));
        }
        if credentials.disk_id().is_empty() {
            return Err(NetworkClientError::InvalidArgument("disk_id"));
        }

        let reconnect = runtime.register_session_with_logical_id(
            logical_session_id,
            connection.clone(),
            session_id,
            credentials,
            compact_versions,
            expected_metadata,
        )?;

        Ok(Self {
            initial_connection: connection,
            initial_session_id: session_id,
            lifecycle: Arc::new(DiskSessionLifecycle {
                terminal_error: Mutex::new(None),
                state: AtomicU8::new(STATE_OPEN),
                terminal_handler: Mutex::new(None),
            }),
            runtime_config,
            reconnect: Some(reconnect),
            compact_context: Arc::new(CompactContextCache::new()),
            io_gate: Arc::new(IoGate::default()),
        })
    }

    pub fn connection(&self) -> &Arc<GatewayConnection> {
        &self.initial_connection
    }

    /// 当前可用的连接。静态会话返回构造时的连接；auto-reconnect 会话只返回
    /// ReconnectSessionState 当前绑定且仍然连通的连接，重连窗口内不回落初值。
    pub fn active_connection(&self) -> Option<Arc<GatewayConnection>> {
        match &self.reconnect {
            Some(reconnect) => reconnect
                .current_connection()
                .filter(|connection| connection.is_connected()),
            None => Some(Arc::clone(&self.initial_connection)),
        }
    }

    pub fn session_compact_version(&self) -> Option<u16> {
        self.active_connection()
            .and_then(|connection| connection.session_compact_version(self.session_id()))
    }

    pub fn runtime(&self) -> Option<GatewayRuntime> {
        self.reconnect.as_ref().map(|reconnect| reconnect.runtime())
    }

    pub fn session_id(&self) -> u64 {
        self.reconnect
            .as_ref()
            .and_then(|reconnect| reconnect.session_id())
            .unwrap_or(self.initial_session_id)
    }

    pub fn runtime_config(&self) -> NetworkRuntimeConfig {
        self.runtime_config.snapshot()
    }

    pub fn set_runtime_config(&self, config: NetworkRuntimeConfig) {
        self.runtime_config.set(config);
    }

    pub(crate) fn set_terminal_handler(
        &self,
        handler: Option<Arc<dyn Fn(NetworkClientError) + Send + Sync>>,
    ) {
        *self
            .lifecycle
            .terminal_handler
            .lock()
            .expect("disk session terminal handler poisoned") = handler;
    }

    pub fn is_closed(&self) -> bool {
        if let Some(reconnect) = &self.reconnect {
            return reconnect.is_closed();
        }
        self.lifecycle.state.load(Ordering::Acquire) != STATE_OPEN
    }

    pub fn is_connection_alive(&self) -> bool {
        self.reconnect
            .as_ref()
            .map(|reconnect| reconnect.is_connection_alive())
            .unwrap_or_else(|| self.initial_connection.is_connected())
    }

    pub fn is_terminal(&self) -> bool {
        if let Some(reconnect) = &self.reconnect {
            return reconnect.is_terminal();
        }
        self.lifecycle
            .terminal_error
            .lock()
            .expect("disk session terminal_error poisoned")
            .is_some()
    }

    pub fn is_reconnecting(&self) -> bool {
        self.reconnect
            .as_ref()
            .is_some_and(|reconnect| reconnect.is_reconnecting())
    }

    pub fn request_reconnect(&self) {
        if let Some(reconnect) = &self.reconnect {
            reconnect.request_reconnect_now();
        }
    }

    pub(crate) fn request_session_restore(&self, generation: u64) -> bool {
        self.reconnect
            .as_ref()
            .is_some_and(|reconnect| reconnect.binding_lost(generation))
    }

    pub fn try_diagnostic_snapshot(&self) -> DiskSessionDiagnosticSnapshot {
        let (session_id, connection, reconnect_snapshot) = match &self.reconnect {
            Some(reconnect) => {
                let snapshot = reconnect.try_snapshot();
                let connection = snapshot
                    .connection
                    .as_ref()
                    .map(|binding| binding.connection.try_diagnostic_snapshot())
                    .unwrap_or_else(|| self.initial_connection.try_diagnostic_snapshot());
                (snapshot.session_id, connection, Some(snapshot))
            }
            None => (
                self.initial_session_id,
                self.initial_connection.try_diagnostic_snapshot(),
                None,
            ),
        };
        let mut snapshot = DiskSessionDiagnosticSnapshot {
            session_id,
            lifecycle_state: self.lifecycle.state.load(Ordering::Acquire),
            connection_alive: connection.connected,
            ..DiskSessionDiagnosticSnapshot::default()
        };
        if let Some(reconnect) = reconnect_snapshot {
            snapshot.reconnect_enabled = true;
            snapshot.reconnect_state = reconnect.phase;
            snapshot.reconnect_generation = reconnect.generation;
            snapshot.reconnect_attempt_count = reconnect.attempt_count;
            snapshot.reconnect_blocked_io = reconnect.blocked_io;
            snapshot.lifecycle_state = if reconnect.phase == RECONNECT_STATE_CLOSING
                || reconnect.phase == RECONNECT_STATE_TERMINAL
            {
                STATE_CLOSED
            } else {
                STATE_OPEN
            };
            if reconnect.terminal_error.is_some() {
                snapshot.terminal_available = true;
                snapshot.terminal = true;
                snapshot.terminal_error_kind = reconnect
                    .terminal_error
                    .as_ref()
                    .map(error_kind)
                    .unwrap_or_default();
            }
            snapshot.session_active_available = reconnect.connection.is_some();
            snapshot.session_active = reconnect
                .connection
                .as_ref()
                .is_some_and(|binding| binding.connection.is_session_active(binding.session_id));
            return snapshot;
        }
        match self.lifecycle.terminal_error.try_lock() {
            Ok(error) => fill_terminal_snapshot(&mut snapshot, error.as_ref()),
            Err(TryLockError::WouldBlock) => {}
            Err(TryLockError::Poisoned(error)) => {
                fill_terminal_snapshot(&mut snapshot, error.into_inner().as_ref())
            }
        }
        if let Some(active) = self
            .initial_connection
            .try_is_session_active(self.initial_session_id)
        {
            snapshot.session_active_available = true;
            snapshot.session_active = active;
        }
        snapshot
    }

    pub(crate) fn mark_closed(&self) {
        self.io_gate.close();
        if let Some(reconnect) = &self.reconnect {
            reconnect.close();
            return;
        }
        self.lifecycle.state.store(STATE_CLOSED, Ordering::Release);
        self.initial_connection
            .clear_session(self.initial_session_id);
    }

    pub fn ensure_usable(&self) -> Result<(), NetworkClientError> {
        if let Some(reconnect) = &self.reconnect {
            reconnect.wait_for_binding().map(|_| ())
        } else {
            self.ensure_static_usable()
        }
    }

    pub fn ensure_currently_usable(&self, timeout: Duration) -> Result<(), NetworkClientError> {
        if let Some(reconnect) = &self.reconnect {
            reconnect.wait_for_current_binding(timeout).map(|_| ())
        } else {
            self.ensure_static_usable()
        }
    }

    pub fn try_ensure_usable(&self) -> Result<(), NetworkClientError> {
        if let Some(reconnect) = &self.reconnect {
            reconnect.try_current_binding().map(|_| ())
        } else {
            self.ensure_static_usable()
        }
    }

    pub(super) fn ensure_static_usable(&self) -> Result<(), NetworkClientError> {
        if let Some(error) = self
            .lifecycle
            .terminal_error
            .lock()
            .expect("disk session terminal_error poisoned")
            .clone()
        {
            return Err(error);
        }

        if self.is_closed() {
            return Err(NetworkClientError::SessionUnavailable);
        }

        if !self.is_connection_alive()
            || !self
                .initial_connection
                .is_session_active(self.initial_session_id)
        {
            self.mark_terminal(NetworkClientError::SessionUnavailable);
            return Err(NetworkClientError::SessionUnavailable);
        }
        Ok(())
    }

    pub fn renegotiate_compact(&self, compact_versions: &[u16]) -> Result<u16, NetworkClientError> {
        let _pause = self.io_gate.pause()?;
        let binding = self.current_binding()?;
        let id = binding.session_id;
        let connection = &binding.connection;
        let opener = crate::session_opener::SessionOpener::new(connection.clone());
        let result = (|| {
            opener.pause(id)?;
            drop(self.io_gate.wait(|s| s.active != 0)?);
            let info = opener.renegotiate(id, compact_versions)?;
            if let Some(reconnect) = &self.reconnect {
                reconnect.commit_compact_versions(&binding, compact_versions)?;
            }
            opener.resume(id)?;
            if !connection.is_session_active(id) || self.is_closed() {
                return Err(NetworkClientError::SessionUnavailable);
            }
            Ok(info.selected_compact_version)
        })();
        if let Err(error) = &result {
            // Never guess that a failed transaction restored the data plane.
            if connection.is_session_active(id) {
                let _ = connection.send_session_close_notice_and_wait(SessionCloseNotice {
                    session_id: id,
                    reason_code: SESSION_CLOSE_REASON_NORMAL_CLOSE,
                });
            }
            if let Some(reconnect) = &self.reconnect {
                reconnect.invalidate_binding(&binding);
            } else if !self.is_closed() {
                self.mark_terminal(error.clone());
            }
        }
        result
    }

    pub fn close(&self) -> Result<(), NetworkClientError> {
        self.io_gate.close();
        if let Some(reconnect) = &self.reconnect {
            reconnect.close();
            return Ok(());
        }
        if self
            .lifecycle
            .state
            .compare_exchange(
                STATE_OPEN,
                STATE_CLOSING,
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .is_err()
        {
            return Ok(());
        }

        if self.can_send_close_notice() {
            let _ =
                self.initial_connection
                    .send_session_close_notice_and_wait(SessionCloseNotice {
                        session_id: self.initial_session_id,
                        reason_code: SESSION_CLOSE_REASON_NORMAL_CLOSE,
                    });
        }

        self.mark_closed();
        Ok(())
    }

    pub(super) fn current_binding(&self) -> Result<SessionBinding, NetworkClientError> {
        self.reconnect
            .as_ref()
            .map(|reconnect| reconnect.wait_for_binding())
            .unwrap_or_else(|| {
                self.ensure_static_usable()?;
                Ok(SessionBinding {
                    connection: Arc::clone(&self.initial_connection),
                    session_id: self.initial_session_id,
                    generation: 0,
                })
            })
    }

    pub(super) fn should_retry_after_disconnect(
        &self,
        binding: &SessionBinding,
        error: &NetworkClientError,
    ) -> bool {
        if self.reconnect.is_none()
            || !matches!(
                error,
                NetworkClientError::SessionUnavailable | NetworkClientError::Transport(_)
            )
        {
            return false;
        }
        let reconnect = self
            .reconnect
            .as_ref()
            .expect("reconnect session should exist");
        if binding.connection.is_connected()
            && !binding.connection.is_session_active(binding.session_id)
        {
            if !self.io_gate.state.lock().expect("io gate poisoned").closed {
                reconnect.invalidate_binding(binding);
            }
        } else {
            reconnect.request_reconnect(binding.generation);
        }
        true
    }

    pub(crate) fn mark_terminal(&self, error: NetworkClientError) {
        self.io_gate.close();
        if let Some(reconnect) = &self.reconnect {
            reconnect.mark_terminal(error);
            return;
        }
        self.lifecycle.state.store(STATE_CLOSED, Ordering::Release);
        let should_notify = {
            let mut terminal_error = self
                .lifecycle
                .terminal_error
                .lock()
                .expect("disk session terminal_error poisoned");
            if terminal_error.is_none() {
                *terminal_error = Some(error.clone());
                true
            } else {
                false
            }
        };
        self.initial_connection
            .clear_session(self.initial_session_id);
        if should_notify {
            let handler = self
                .lifecycle
                .terminal_handler
                .lock()
                .expect("disk session terminal handler poisoned")
                .clone();
            if let Some(handler) = handler {
                handler(error);
            }
        }
    }

    pub(super) fn can_send_close_notice(&self) -> bool {
        self.lifecycle
            .terminal_error
            .lock()
            .expect("disk session terminal_error poisoned")
            .is_none()
            && self.is_connection_alive()
            && self
                .initial_connection
                .is_session_active(self.initial_session_id)
    }
}
