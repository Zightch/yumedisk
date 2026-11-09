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
    pub(super) connection: Arc<GatewayConnection>,
    pub(super) session_id: u64,
    pub(super) lifecycle: Arc<DiskSessionLifecycle>,
    pub(super) runtime_config: NetworkRuntimeConfigHandle,
    pub(super) reconnect: Option<Arc<ReconnectSession>>,
    pub(super) compact_context: Arc<CompactContextCache>,
}

/// 每个会话复用一份 compact Context；按版本缓存，版本变化时重建。
pub(super) struct CompactContextCache {
    context: Mutex<Option<(u16, CompactContext)>>,
}

impl CompactContextCache {
    pub(super) fn new() -> Self {
        Self {
            context: Mutex::new(None),
        }
    }

    /// 用指定版本的 Context 执行一次编解码；版本变化时重建。
    pub(super) fn with_context<R>(
        &self,
        version: u16,
        run: impl FnOnce(&mut CompactContext) -> R,
    ) -> Result<R, NetworkClientError> {
        let mut guard = self
            .context
            .lock()
            .map_err(|_| NetworkClientError::SessionUnavailable)?;
        let needs_rebuild = match guard.as_ref() {
            Some((cached, _)) => *cached != version,
            None => true,
        };
        if needs_rebuild {
            let context = CompactContext::for_version(version).map_err(|_| {
                NetworkClientError::Protocol(ProtocolClientError::InvalidBody("compact_context"))
            })?;
            *guard = Some((version, context));
        }
        let context = &mut guard.as_mut().expect("context was just initialized").1;
        Ok(run(context))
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
