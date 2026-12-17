//! One logical disk session over a gateway connection: lifecycle state, data
//! plane requests and the binding it currently reads through.
//!
//! `session` owns construction, state queries, usability checks and teardown;
//! `data_plane` owns the read/write requests.

mod data_plane;
mod session;

#[cfg(test)]
mod tests;

use std::fmt;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::atomic::AtomicU8;
use std::sync::atomic::Ordering;

use crate::diagnostics::DiskSessionDiagnosticSnapshot;
use crate::diagnostics::error_kind;
use crate::error::NetworkClientError;
use crate::gateway_connection::GatewayConnection;
use crate::protocol_client::ProtocolClientError;
use crate::protocol_client::ProtocolStatusCode;
use crate::reconnectable_session::ReconnectSession;
use crate::runtime_config::NetworkRuntimeConfigHandle;

use compact::CompactContext;

const STATE_OPEN: u8 = 0;
const STATE_CLOSING: u8 = 1;
const STATE_CLOSED: u8 = 2;

#[derive(Debug, Clone)]
pub struct DiskSession {
    // 构造时的连接与会话 ID：仅静态会话（无 auto-reconnect）以它们为权威。
    // auto-reconnect 会话以 ReconnectSessionState 为权威，MatrixRuntime binding
    // 只是诊断投影；这里的初值不参与重连后的活动连接判定。
    pub(super) initial_connection: Arc<GatewayConnection>,
    pub(super) initial_session_id: u64,
    pub(super) lifecycle: Arc<DiskSessionLifecycle>,
    pub(super) runtime_config: NetworkRuntimeConfigHandle,
    pub(super) reconnect: Option<Arc<ReconnectSession>>,
    pub(super) compact_context: Arc<CompactContextCache>,
    pub(super) io_gate: Arc<IoGate>,
}

/// Pause follows all submitted frames. Version changes additionally wait for
/// every response to be decoded, including responses already handed to a reader.
#[derive(Debug, Default)]
pub(super) struct IoGate {
    state: Mutex<IoGateState>,
    changed: Condvar,
}

#[derive(Debug, Default)]
struct IoGateState {
    paused: bool,
    closed: bool,
    submitting: usize,
    active: usize,
}

impl IoGate {
    fn enter(&self) -> Result<IoGateGuard<'_>, NetworkClientError> {
        let mut state = self.wait(|s| s.paused)?;
        state.submitting += 1;
        state.active += 1;
        Ok(IoGateGuard {
            gate: self,
            submitted: false,
        })
    }

    fn wait(
        &self,
        blocked: impl Fn(&IoGateState) -> bool,
    ) -> Result<std::sync::MutexGuard<'_, IoGateState>, NetworkClientError> {
        let state = self.state.lock().expect("io gate poisoned");
        let state = self
            .changed
            .wait_while(state, |s| !s.closed && blocked(s))
            .expect("io gate poisoned");
        if state.closed {
            return Err(NetworkClientError::SessionUnavailable);
        }
        Ok(state)
    }

    fn pause(&self) -> Result<PauseGuard<'_>, NetworkClientError> {
        self.wait(|s| s.paused)?.paused = true;
        let guard = PauseGuard(self);
        drop(self.wait(|s| s.submitting != 0)?);
        Ok(guard)
    }

    fn close(&self) {
        self.state.lock().expect("io gate poisoned").closed = true;
        self.changed.notify_all();
    }
}

struct PauseGuard<'a>(&'a IoGate);
impl Drop for PauseGuard<'_> {
    fn drop(&mut self) {
        self.0.state.lock().expect("io gate poisoned").paused = false;
        self.0.changed.notify_all();
    }
}

struct IoGateGuard<'a> {
    gate: &'a IoGate,
    submitted: bool,
}
impl IoGateGuard<'_> {
    fn submitted(&mut self) {
        self.submitted = true;
        self.gate.state.lock().expect("io gate poisoned").submitting -= 1;
        self.gate.changed.notify_all();
    }
}
impl Drop for IoGateGuard<'_> {
    fn drop(&mut self) {
        let mut state = self.gate.state.lock().expect("io gate poisoned");
        if !self.submitted {
            state.submitting -= 1;
        }
        state.active -= 1;
        self.gate.changed.notify_all();
    }
}

/// 每个会话按版本复用的 compact Context 池。encode/decode 需要独占
/// `&mut Context`，所以不能只留一个全局 Context；这里用小对象池，锁只保
/// 护取出和放回，创建在锁外完成，避免 8 个读 worker 和写 worker 互相串行。
pub(super) struct CompactContextCache {
    pool: Mutex<ContextPool>,
}

const MAX_IDLE_CONTEXTS: usize = 8;

struct ContextPool {
    version: u16,
    idle: Vec<CompactContext>,
}

impl CompactContextCache {
    pub(super) fn new() -> Self {
        Self {
            pool: Mutex::new(ContextPool {
                version: compact::VERSION_RAW,
                idle: Vec::new(),
            }),
        }
    }

    /// 用指定版本的 Context 执行一次编解码；池为空时新建，版本变化时清空。
    pub(super) fn with_context<R>(
        &self,
        version: u16,
        run: impl FnOnce(&mut CompactContext) -> R,
    ) -> Result<R, NetworkClientError> {
        let mut pooled = self.checkout(version)?;
        Ok(run(&mut pooled))
    }

    fn checkout(&self, version: u16) -> Result<PooledContext<'_>, NetworkClientError> {
        {
            let mut pool = self
                .pool
                .lock()
                .map_err(|_| NetworkClientError::SessionUnavailable)?;
            if pool.version != version {
                pool.idle.clear();
                pool.version = version;
            }
            if let Some(context) = pool.idle.pop() {
                return Ok(PooledContext {
                    cache: self,
                    version,
                    context: Some(context),
                });
            }
        }
        let context = CompactContext::for_version(version).map_err(|_| {
            NetworkClientError::Protocol(ProtocolClientError::InvalidBody("compact_context"))
        })?;
        Ok(PooledContext {
            cache: self,
            version,
            context: Some(context),
        })
    }
}

/// 从池里借出的 Context；Drop 时放回同一版本的池，池满或版本已变则丢弃。
struct PooledContext<'a> {
    cache: &'a CompactContextCache,
    version: u16,
    context: Option<CompactContext>,
}

impl std::ops::Deref for PooledContext<'_> {
    type Target = CompactContext;

    fn deref(&self) -> &Self::Target {
        self.context.as_ref().expect("pooled compact context")
    }
}

impl std::ops::DerefMut for PooledContext<'_> {
    fn deref_mut(&mut self) -> &mut Self::Target {
        self.context.as_mut().expect("pooled compact context")
    }
}

impl Drop for PooledContext<'_> {
    fn drop(&mut self) {
        let Some(context) = self.context.take() else {
            return;
        };
        let Ok(mut pool) = self.cache.pool.lock() else {
            return;
        };
        if pool.version == self.version && pool.idle.len() < MAX_IDLE_CONTEXTS {
            pool.idle.push(context);
        }
    }
}

impl fmt::Debug for CompactContextCache {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter.write_str("CompactContextCache")
    }
}

pub(super) struct DiskSessionLifecycle {
    pub(super) terminal_error: Mutex<Option<NetworkClientError>>,
    pub(super) state: AtomicU8,
    pub(super) terminal_handler: Mutex<Option<Arc<dyn Fn(NetworkClientError) + Send + Sync>>>,
}

impl fmt::Debug for DiskSessionLifecycle {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("DiskSessionLifecycle")
            .field("state", &self.state.load(Ordering::Acquire))
            .field(
                "terminal_error",
                &self
                    .terminal_error
                    .lock()
                    .expect("disk session terminal_error poisoned")
                    .as_ref()
                    .map(error_kind),
            )
            .finish()
    }
}

pub(super) fn fill_terminal_snapshot(
    snapshot: &mut DiskSessionDiagnosticSnapshot,
    error: Option<&NetworkClientError>,
) {
    snapshot.terminal_available = true;
    snapshot.terminal = error.is_some();
    snapshot.terminal_error_kind = error.map(error_kind).unwrap_or(0);
}

pub(super) fn map_request_error<'a>(
    session: &'a DiskSession,
) -> impl FnOnce(ProtocolClientError) -> NetworkClientError + 'a {
    move |error| {
        let mapped = map_data_plane_error(error);
        if is_terminal_session_error(&mapped) {
            session.mark_terminal(mapped.clone());
        }
        mapped
    }
}

pub(super) fn is_terminal_session_error(error: &NetworkClientError) -> bool {
    matches!(error, NetworkClientError::Protocol(_))
}

pub(super) fn map_data_plane_error(error: ProtocolClientError) -> NetworkClientError {
    match error {
        ProtocolClientError::GatewayStatus(ProtocolStatusCode::ErrSessionUnavailable) => {
            NetworkClientError::SessionUnavailable
        }
        ProtocolClientError::GatewayStatus(ProtocolStatusCode::ErrIoOutOfRange) => {
            NetworkClientError::InvalidIo("out_of_range")
        }
        ProtocolClientError::GatewayStatus(ProtocolStatusCode::ErrIoTooLarge) => {
            NetworkClientError::InvalidIo("too_large")
        }
        ProtocolClientError::GatewayStatus(ProtocolStatusCode::ErrIoReadOnly) => {
            NetworkClientError::InvalidIo("read_only")
        }
        ProtocolClientError::GatewayStatus(ProtocolStatusCode::ErrIoFailed) => {
            NetworkClientError::IoFailed
        }
        other => NetworkClientError::Protocol(other),
    }
}
