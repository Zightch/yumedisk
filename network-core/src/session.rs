mod control;
mod data;
mod handshake;
mod lifecycle;
mod notices;

use data::{DataProgress, MAX_DATA_IO_WORKERS};
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::Weak;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::time::Duration;

use crate::codec::PayloadCodec;
use crate::connection::Connection;
use crate::diagnostics::ConnectionDiagnosticSnapshot;
use crate::diagnostics::DiskSessionDiagnosticSnapshot;
use crate::endpoint::Endpoint;
use crate::error::NetworkClientError;
use crate::runtime::RuntimeInner;
use crate::runtime::SessionStatus;
use crate::types::AuthCredentials;
use crate::types::LogicalSessionId;
use crate::types::ReconnectPolicy;
use crate::types::SessionCloseReason;
use crate::types::SessionLifecycleState;
use crate::types::SessionMetadata;
use crate::work_pool::WorkPool;

const CLOSE_NOTICE_TIMEOUT: Duration = Duration::from_secs(1);

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum RestoreOutcome {
    Ready,
    Retry,
    Terminal,
    Closed,
    ConnectionLost,
}

// Only the current handshake may stage notices. Its owner follows the
// wire session through publication, cancellation and cleanup.
struct Opening {
    connection: Arc<Connection>,
    owner_id: u64,
    close: Option<SessionCloseReason>,
    changes: usize,
}

#[derive(Clone)]
struct Binding {
    owner_id: u64,
    connection: Arc<Connection>,
    generation: u64,
    wire_session_id: u64,
    retired: Arc<AtomicBool>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum DataGate {
    Open,
    Retiring,
    Blocked,
    Closed,
}

struct SessionState {
    lifecycle: SessionLifecycleState,
    terminal_error: Option<NetworkClientError>,
    cleanup_done: bool,
    binding: Option<Binding>,
    opening: Option<Opening>,
    last_generation: u64,
    last_connection_snapshot: Option<ConnectionDiagnosticSnapshot>,
    metadata: Option<SessionMetadata>,
    selected_version: u16,
    progress: DataProgress,
    data_gate: DataGate,
    control_in_progress: bool,
    reconnect_attempt_count: u64,
    blocked_io_waiters: u64,
}

impl SessionState {
    fn new() -> Self {
        Self {
            lifecycle: SessionLifecycleState::Opening,
            terminal_error: None,
            cleanup_done: false,
            binding: None,
            opening: None,
            last_generation: 0,
            last_connection_snapshot: None,
            metadata: None,
            selected_version: 0,
            progress: DataProgress::default(),
            data_gate: DataGate::Blocked,
            control_in_progress: false,
            reconnect_attempt_count: 0,
            blocked_io_waiters: 0,
        }
    }

    // Retire queued and not-yet-submitted work with this exact binding.
    fn take_binding(&mut self) -> Option<Binding> {
        let binding = self.binding.take()?;
        binding.retired.store(true, Ordering::Release);
        self.progress = DataProgress::default();
        Some(binding)
    }

    fn stopped_error(&self) -> Option<NetworkClientError> {
        match self.lifecycle {
            SessionLifecycleState::Closed => Some(NetworkClientError::SessionUnavailable),
            SessionLifecycleState::Terminal => Some(
                self.terminal_error
                    .clone()
                    .unwrap_or(NetworkClientError::SessionUnavailable),
            ),
            _ => None,
        }
    }
}

struct ControlGuard<'a> {
    session: &'a SessionInner,
}

impl Drop for ControlGuard<'_> {
    fn drop(&mut self) {
        let mut state = self.session.state.lock().unwrap_or_else(|e| e.into_inner());
        state.control_in_progress = false;
        self.session.condvar.notify_all();
    }
}

pub(crate) struct StopPlan {
    binding: Option<Binding>,
}

pub(crate) struct SessionInner {
    // Shared by native calls, ByteIO handles and session clones. The queue is
    // independent of binding retirement and close, which must wake active I/O.
    ranges: byteio::RangeLock,
    logical_session_id: LogicalSessionId,
    endpoint: Arc<Endpoint>,
    credentials: AuthCredentials,
    reconnect: ReconnectPolicy,
    codec: Arc<dyn PayloadCodec>,
    control_timeout: Duration,
    runtime: Weak<RuntimeInner>,
    workers: WorkPool,
    stopped: AtomicBool,
    state: Mutex<SessionState>,
    condvar: Condvar,
}

impl SessionInner {
    pub(crate) fn new(
        logical_session_id: LogicalSessionId,
        endpoint: Arc<Endpoint>,
        credentials: AuthCredentials,
        reconnect: ReconnectPolicy,
        codec: Arc<dyn PayloadCodec>,
        control_timeout: Duration,
        runtime: Weak<RuntimeInner>,
    ) -> Arc<Self> {
        let workers = WorkPool::new(
            MAX_DATA_IO_WORKERS,
            format!("nc-session-{}-worker", logical_session_id.get()),
        );
        Arc::new(Self {
            ranges: byteio::RangeLock::default(),
            logical_session_id,
            endpoint,
            credentials,
            reconnect,
            codec,
            control_timeout,
            runtime,
            workers,
            stopped: AtomicBool::new(false),
            state: Mutex::new(SessionState::new()),
            condvar: Condvar::new(),
        })
    }

    pub(crate) fn belongs_to(&self, endpoint: &Endpoint) -> bool {
        std::ptr::eq(self.endpoint.as_ref(), endpoint)
    }

    pub(crate) fn is_auto_reconnect(&self) -> bool {
        self.reconnect.is_auto()
    }

    pub(crate) fn lifecycle_state(&self) -> SessionLifecycleState {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .lifecycle
    }

    pub(crate) fn logical_session_id(&self) -> LogicalSessionId {
        self.logical_session_id
    }

    fn runtime_closing(&self) -> bool {
        self.runtime
            .upgrade()
            .is_some_and(|runtime| runtime.is_closing())
    }

    fn is_stopped(&self) -> bool {
        self.stopped.load(Ordering::Acquire)
    }

    fn begin_control(&self) -> Result<ControlGuard<'_>, NetworkClientError> {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        loop {
            if let Some(error) = state.stopped_error() {
                return Err(error);
            }
            if !state.control_in_progress && state.data_gate != DataGate::Retiring {
                state.control_in_progress = true;
                return Ok(ControlGuard { session: self });
            }
            state = self.condvar.wait(state).unwrap_or_else(|e| e.into_inner());
        }
    }

    fn subtract_blocked_waiters(state: &mut SessionState) {
        state.blocked_io_waiters = state.blocked_io_waiters.saturating_sub(1);
    }

    fn emit_data_changed(&self, count: usize) {
        if count == 0 {
            return;
        }
        if let Some(runtime) = self.runtime.upgrade() {
            for _ in 0..count {
                runtime.emit_session_data_changed(self.logical_session_id);
            }
        }
    }

    pub(crate) fn status(&self) -> SessionStatus {
        let state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        let connection_available = state.lifecycle == SessionLifecycleState::Ready
            && state
                .binding
                .as_ref()
                .is_some_and(|binding| binding.connection.is_alive());
        SessionStatus {
            lifecycle: state.lifecycle,
            connection_available,
            reconnecting: self.reconnect.is_auto()
                && state.lifecycle == SessionLifecycleState::WaitingBinding,
            auto_reconnect: self.reconnect.is_auto(),
        }
    }

    pub(crate) fn ensure_usable(&self) -> Result<(), NetworkClientError> {
        let state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(error) = state.stopped_error() {
            return Err(error);
        }
        if state.lifecycle != SessionLifecycleState::Ready
            || state.data_gate != DataGate::Open
            || state
                .binding
                .as_ref()
                .is_none_or(|binding| !binding.connection.is_alive())
        {
            return Err(NetworkClientError::SessionUnavailable);
        }
        Ok(())
    }

    pub(crate) fn wait_until_available(self: &Arc<Self>) -> Result<(), NetworkClientError> {
        self.wait_for_data().map(drop)
    }

    fn wait_for_data(
        self: &Arc<Self>,
    ) -> Result<std::sync::MutexGuard<'_, SessionState>, NetworkClientError> {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        let mut counted = false;
        loop {
            if let Some(error) = state.stopped_error() {
                if counted {
                    Self::subtract_blocked_waiters(&mut state);
                }
                return Err(error);
            }
            if state.lifecycle == SessionLifecycleState::Ready
                && state.data_gate == DataGate::Open
                && state
                    .binding
                    .as_ref()
                    .is_some_and(|binding| binding.connection.is_alive())
            {
                if counted {
                    Self::subtract_blocked_waiters(&mut state);
                }
                return Ok(state);
            }
            if state
                .binding
                .as_ref()
                .is_some_and(|binding| !binding.connection.is_alive())
            {
                let generation = state.binding.as_ref().map(|binding| binding.generation);
                drop(state);
                if let Some(generation) = generation {
                    self.handle_connection_loss(generation, None);
                }
                state = self.state.lock().unwrap_or_else(|e| e.into_inner());
                continue;
            }
            if !counted {
                state.blocked_io_waiters += 1;
                counted = true;
            }
            state = self.condvar.wait(state).unwrap_or_else(|e| e.into_inner());
        }
    }

    pub(crate) fn metadata(&self) -> SessionMetadata {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .metadata
            .unwrap_or(SessionMetadata {
                disk_size_bytes: 0,
                read_only: false,
                backend_id: [0; 16],
            })
    }

    pub(crate) fn remote_disk_id(&self) -> &str {
        self.credentials.disk_id()
    }

    pub(crate) fn compact_version(&self) -> Option<u16> {
        let state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        if state.binding.is_some() || state.lifecycle == SessionLifecycleState::Ready {
            Some(state.selected_version)
        } else {
            None
        }
    }

    pub(crate) fn diagnostic_snapshot(&self) -> DiskSessionDiagnosticSnapshot {
        let fallback_connection = ConnectionDiagnosticSnapshot::default();
        let Ok(state) = self.state.try_lock() else {
            return DiskSessionDiagnosticSnapshot {
                session_id: self.logical_session_id.get(),
                logical_session_id: self.logical_session_id,
                wire_session_id: None,
                lifecycle_state: SessionLifecycleState::Opening,
                terminal_available: false,
                terminal: false,
                terminal_error_kind: 0,
                connection_alive: false,
                session_active_available: false,
                session_active: false,
                reconnect_enabled: self.reconnect.is_auto(),
                reconnect_state: 0,
                reconnect_generation: 0,
                reconnect_attempt_count: 0,
                reconnect_blocked_io: 0,
                connection: fallback_connection,
            };
        };
        let wire_session_id = state
            .binding
            .as_ref()
            .map(|binding| binding.wire_session_id);
        let binding = state.binding.clone();
        let last_snapshot = state.last_connection_snapshot.clone();
        let snapshot = DiskSessionDiagnosticSnapshot {
            session_id: self.logical_session_id.get(),
            logical_session_id: self.logical_session_id,
            wire_session_id,
            lifecycle_state: state.lifecycle,
            terminal_available: true,
            terminal: state.lifecycle == SessionLifecycleState::Terminal,
            terminal_error_kind: state
                .terminal_error
                .as_ref()
                .map(NetworkClientError::diagnostic_kind)
                .unwrap_or(0),
            connection_alive: binding
                .as_ref()
                .is_some_and(|binding| binding.connection.is_alive()),
            session_active_available: true,
            session_active: state.lifecycle == SessionLifecycleState::Ready
                && binding
                    .as_ref()
                    .is_some_and(|binding| binding.connection.is_alive()),
            reconnect_enabled: self.reconnect.is_auto(),
            reconnect_state: if state.lifecycle == SessionLifecycleState::WaitingBinding {
                1
            } else if state.lifecycle == SessionLifecycleState::Opening {
                2
            } else {
                0
            },
            reconnect_generation: if state.last_generation != 0 {
                state.last_generation
            } else {
                binding
                    .as_ref()
                    .map(|binding| binding.generation)
                    .unwrap_or(0)
            },
            reconnect_attempt_count: state.reconnect_attempt_count,
            reconnect_blocked_io: state.blocked_io_waiters,
            connection: fallback_connection,
        };
        drop(state);
        let connection = match binding {
            Some(binding) => binding.connection.diagnostic_snapshot(),
            None => last_snapshot.unwrap_or_default(),
        };
        DiskSessionDiagnosticSnapshot {
            connection,
            ..snapshot
        }
    }
}

#[derive(Clone)]
pub struct DiskSession {
    inner: Arc<SessionInner>,
}

impl DiskSession {
    pub(crate) fn from_inner(inner: Arc<SessionInner>) -> Self {
        Self { inner }
    }

    pub fn logical_session_id(&self) -> LogicalSessionId {
        self.inner.logical_session_id()
    }

    /// Logical session identity as a number. This is the same value used by
    /// runtime events and the product diagnostic snapshot.
    pub fn session_id(&self) -> u64 {
        self.inner.logical_session_id().get()
    }

    pub fn remote_disk_id(&self) -> &str {
        self.inner.remote_disk_id()
    }

    pub fn metadata(&self) -> SessionMetadata {
        self.inner.metadata()
    }

    pub fn compact_version(&self) -> Option<u16> {
        self.inner.compact_version()
    }

    pub fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), NetworkClientError> {
        let _guard = self.inner.ranges.read(offset, buffer.len() as u64);
        self.inner.read_at(offset, buffer)
    }

    pub fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), NetworkClientError> {
        let _guard = self.inner.ranges.write(offset, data.len() as u64);
        self.inner.write_at(offset, data)
    }

    pub(crate) fn fill_validated(
        &self,
        offset: u64,
        length: u64,
        value: u8,
    ) -> Result<(), byteio::Status> {
        let _guard = self.inner.ranges.write(offset, length);
        byteio::fill_chunks(offset, length, value, |pos, bytes| {
            self.inner
                .write_at(pos, bytes)
                .map_err(|e| self.byteio_status(e))
        })
    }

    pub fn status(&self) -> SessionStatus {
        self.inner.status()
    }

    pub fn ensure_usable(&self) -> Result<(), NetworkClientError> {
        self.inner.ensure_usable()
    }

    pub fn wait_until_available(&self) -> Result<(), NetworkClientError> {
        self.inner.wait_until_available()
    }

    pub fn refresh_compact(&self) -> Result<(), NetworkClientError> {
        self.inner.refresh_compact()
    }

    pub fn close(&self) -> Result<(), NetworkClientError> {
        self.inner.close_internal()
    }

    pub fn diagnostic_snapshot(&self) -> DiskSessionDiagnosticSnapshot {
        self.inner.diagnostic_snapshot()
    }
}

impl std::fmt::Debug for DiskSession {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("DiskSession")
            .field("logical_session_id", &self.logical_session_id())
            .field("remote_disk_id", &self.remote_disk_id())
            .finish()
    }
}

#[cfg(all(test, feature = "test-support"))]
mod tests {
    use super::*;
    use crate::connection::SessionObserver;
    use crate::test_support::{MockGateway, MockGatewayConfig, TestCodec, test_runtime};
    use std::{thread, time::Instant};

    #[test]
    fn old_owner_cannot_cancel_reopened_logical_session_or_unregister_its_wire() {
        let gateway =
            MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 65536, false)).unwrap();
        let runtime = test_runtime();
        let _lease = runtime.acquire_endpoint(gateway.server_url()).unwrap();
        let open = || {
            let mut request =
                gateway.open_request(LogicalSessionId::new(99), Arc::new(TestCodec::new(vec![0])));
            request.reconnect = ReconnectPolicy::Disabled;
            runtime.open_session(request).unwrap()
        };
        let old = open();
        let previous = old.inner.state.lock().unwrap().binding.clone().unwrap();
        old.close().unwrap();
        let session = open();
        let current = session.inner.state.lock().unwrap().binding.clone().unwrap();
        assert!(Arc::ptr_eq(&previous.connection, &current.connection));
        assert_ne!(previous.owner_id, current.owner_id);
        gateway.set_hold_reads(true);
        let reader = session.clone();
        let read = thread::spawn(move || reader.read_at(0, &mut [0; 128]));
        let deadline = Instant::now() + Duration::from_secs(2);
        while gateway.read_request_count() == 0 {
            assert!(Instant::now() < deadline);
            thread::yield_now();
        }
        previous
            .connection
            .evict_owner(previous.owner_id, NetworkClientError::SessionUnavailable);
        assert!(
            !previous
                .connection
                .unregister_wire_session(current.wire_session_id, previous.owner_id)
        );
        session.inner.on_close_notice(
            previous.generation,
            previous.owner_id,
            SessionCloseReason::ProtocolError,
        );
        session.refresh_compact().unwrap();
        read.join().unwrap().unwrap();
        session.close().unwrap();
        runtime.close_all();
    }
}
