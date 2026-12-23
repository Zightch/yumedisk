mod connection;
mod recovery;

use std::collections::HashSet;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::Weak;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::thread;
use std::thread::JoinHandle;
use std::time::Duration;

use crate::connection::Connection;
use crate::diagnostics::ConnectionDiagnosticSnapshot;
use crate::diagnostics::NetworkDisconnectDiagnostic;
use crate::diagnostics::NetworkDisconnectReason;
use crate::error::NetworkClientError;
use crate::runtime::RuntimeConfig;
use crate::runtime::RuntimeInner;
use crate::session::RestoreOutcome;
use crate::transport;
use crate::types::ServerUrl;

struct ConnectRound {
    result: Mutex<Option<Result<Arc<Connection>, NetworkClientError>>>,
    condvar: Condvar,
}

impl ConnectRound {
    fn new() -> Self {
        Self {
            result: Mutex::new(None),
            condvar: Condvar::new(),
        }
    }

    fn publish(&self, result: Result<Arc<Connection>, NetworkClientError>) {
        let mut slot = self.result.lock().unwrap_or_else(|e| e.into_inner());
        *slot = Some(result);
        self.condvar.notify_all();
    }

    fn wait(&self) -> Result<Arc<Connection>, NetworkClientError> {
        let mut slot = self.result.lock().unwrap_or_else(|e| e.into_inner());
        while slot.is_none() {
            slot = self.condvar.wait(slot).unwrap_or_else(|e| e.into_inner());
        }
        slot.as_ref().expect("connect round result").clone()
    }
}

struct ConnectAttemptError {
    error: NetworkClientError,
    generation: u64,
}

struct EndpointState {
    next_generation: u64,
    current: Option<Arc<Connection>>,
    active_round: Option<Arc<ConnectRound>>,
    leases: HashSet<u64>,
    next_lease_id: u64,
    cleanup_in_progress: usize,
    closed: bool,
    auto_recovery_blocked: bool,
    recovery_running: bool,
    recovery_requested: bool,
    retired_connections: Vec<Arc<Connection>>,
    recovery_handles: Vec<JoinHandle<()>>,
}

impl EndpointState {
    fn new() -> Self {
        Self {
            next_generation: 1,
            current: None,
            active_round: None,
            leases: HashSet::new(),
            next_lease_id: 1,
            cleanup_in_progress: 0,
            closed: false,
            auto_recovery_blocked: false,
            recovery_running: false,
            recovery_requested: false,
            retired_connections: Vec::new(),
            recovery_handles: Vec::new(),
        }
    }
}

pub(crate) struct Endpoint {
    pub(crate) url: ServerUrl,
    runtime: Weak<RuntimeInner>,
    config: RuntimeConfig,
    state: Mutex<EndpointState>,
    condvar: Condvar,
    closing: AtomicBool,
}

pub(crate) struct CleanupGuard {
    endpoint: Arc<Endpoint>,
}

impl Drop for CleanupGuard {
    fn drop(&mut self) {
        self.endpoint.end_cleanup();
    }
}

impl Endpoint {
    pub(crate) fn new(
        url: ServerUrl,
        runtime: Weak<RuntimeInner>,
        config: RuntimeConfig,
    ) -> Arc<Self> {
        Arc::new(Self {
            url,
            runtime,
            config,
            state: Mutex::new(EndpointState::new()),
            condvar: Condvar::new(),
            closing: AtomicBool::new(false),
        })
    }

    pub(crate) fn reserve_lease(&self) -> u64 {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        let id = state.next_lease_id;
        state.next_lease_id = state.next_lease_id.saturating_add(1).max(1);
        state.leases.insert(id);
        id
    }

    pub(crate) fn release_lease(&self, lease_id: u64) {
        {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            state.leases.remove(&lease_id);
        }
        if let Some(runtime) = self.runtime.upgrade() {
            runtime.reclaim_endpoint_if_idle(self);
        }
    }

    pub(crate) fn begin_cleanup(self: &Arc<Self>) -> CleanupGuard {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        state.cleanup_in_progress += 1;
        CleanupGuard {
            endpoint: Arc::clone(self),
        }
    }

    fn end_cleanup(&self) {
        {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            state.cleanup_in_progress = state.cleanup_in_progress.saturating_sub(1);
        }
        if let Some(runtime) = self.runtime.upgrade() {
            runtime.reclaim_endpoint_if_idle(self);
        }
    }

    pub(crate) fn is_idle(&self) -> bool {
        let state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        state.leases.is_empty() && state.cleanup_in_progress == 0
    }

    pub(crate) fn lease_count(&self) -> usize {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .leases
            .len()
    }

    pub(crate) fn current_connection(&self) -> Option<Arc<Connection>> {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .current
            .clone()
            .filter(|connection| connection.is_alive())
    }

    pub(crate) fn is_closed(&self) -> bool {
        self.state.lock().unwrap_or_else(|e| e.into_inner()).closed
    }

    fn is_auto_recovery_blocked(&self) -> bool {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .auto_recovery_blocked
    }

    fn reap_retired_connections(&self) {
        let retired: Vec<Arc<Connection>> = {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            std::mem::take(&mut state.retired_connections)
        };
        for connection in retired {
            connection.shutdown_and_join();
        }
    }

    fn take_finished_recovery_handles(&self) -> Vec<JoinHandle<()>> {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        let mut keep = Vec::new();
        let mut finished = Vec::new();
        for handle in state.recovery_handles.drain(..) {
            if handle.is_finished() {
                finished.push(handle);
            } else {
                keep.push(handle);
            }
        }
        state.recovery_handles = keep;
        finished
    }

    fn join_handles(handles: Vec<JoinHandle<()>>) {
        let current = thread::current().id();
        for handle in handles {
            if handle.thread().id() != current {
                let _ = handle.join();
            }
        }
    }
}
