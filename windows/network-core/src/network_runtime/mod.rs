//! Host-independent endpoint/session boundary for YumeDisk network disks.
//!
//! Layering: `endpoint` owns the per-endpoint connection generation slots and
//! acquire leases, `opening` owns session open/acquire, and `registry` owns
//! session registration, matrix mirroring and disconnect notices. This file
//! is the module entry point: it declares the layers, keeps the shared
//! vocabulary and holds the runtime core that the layers build on.

mod endpoint;
mod opening;
mod registry;

#[cfg(test)]
mod tests;

use std::collections::BTreeMap;
use std::fmt;
use std::sync::Arc;
use std::sync::Mutex;
use std::time::Duration;

use crate::connection_authenticator::AuthCredentials;
use crate::disk_session::DiskSession;
use crate::error::NetworkClientError;
use crate::matrix_runtime::EndpointKey;
use crate::matrix_runtime::LogicalSessionId;
use crate::matrix_runtime::MatrixRuntime;
use crate::matrix_runtime::ReconnectPolicy;
use crate::runtime_config::NetworkRuntimeConfigHandle;
use crate::server_url::ServerUrl;
use crate::session_describer::SessionMetadata;

pub use self::endpoint::AcquiredEndpoint;
use self::endpoint::*;

const ACQUIRE_WAIT_TIMEOUT: Duration = Duration::from_secs(5);
const SESSION_READY_WAIT_TIMEOUT: Duration = Duration::from_secs(5);

#[derive(Debug, Clone)]
pub struct NetworkSessionRequest {
    pub logical_session_id: LogicalSessionId,
    pub server_url: ServerUrl,
    pub credentials: AuthCredentials,
    pub reconnect: ReconnectPolicy,
    pub runtime_config: NetworkRuntimeConfigHandle,
    /// 本次会话广告的 compact 版本集；由挂载时的 cache 开关决定，
    /// 重连时复用。
    pub compact_versions: Vec<u16>,
}

#[derive(Debug, Clone)]
pub struct OpenedNetworkSession {
    pub logical_session_id: LogicalSessionId,
    pub endpoint: EndpointKey,
    pub disk_id: String,
    pub metadata: SessionMetadata,
    pub session: DiskSession,
}

#[derive(Debug, Clone)]
pub enum NetworkRuntimeEvent {
    SessionTerminal {
        logical_session_id: LogicalSessionId,
        error: NetworkClientError,
    },
    SessionDataChanged {
        logical_session_id: LogicalSessionId,
    },
}

type NetworkRuntimeEventHandler = Arc<dyn Fn(NetworkRuntimeEvent) + Send + Sync>;

#[derive(Clone)]
pub struct NetworkRuntime {
    inner: Arc<NetworkRuntimeInner>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct MatrixDiagnosticSnapshot {
    pub endpoints: Vec<crate::matrix_runtime::EndpointState>,
    pub sessions: Vec<crate::matrix_runtime::LogicalSessionState>,
}

impl fmt::Debug for NetworkRuntime {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        let (endpoint_count, connected_count) = self.connection_counts();
        formatter
            .debug_struct("NetworkRuntime")
            .field("endpoint_count", &endpoint_count)
            .field("connected_count", &connected_count)
            .finish()
    }
}

struct NetworkRuntimeInner {
    endpoints: Mutex<BTreeMap<EndpointKey, Arc<EndpointEntry>>>,
    matrix: Mutex<MatrixRuntime>,
    sessions: Mutex<BTreeMap<LogicalSessionId, LogicalSessionRecord>>,
    pending_sessions: Mutex<BTreeMap<LogicalSessionId, EndpointKey>>,
    event_handler: Mutex<Option<NetworkRuntimeEventHandler>>,
    closing: Mutex<bool>,
}

struct LogicalSessionRecord {
    endpoint: EndpointKey,
    session: DiskSession,
}

impl NetworkRuntime {
    pub fn new() -> Self {
        Self {
            inner: Arc::new(NetworkRuntimeInner {
                endpoints: Mutex::new(BTreeMap::new()),
                matrix: Mutex::new(MatrixRuntime::default()),
                sessions: Mutex::new(BTreeMap::new()),
                pending_sessions: Mutex::new(BTreeMap::new()),
                event_handler: Mutex::new(None),
                closing: Mutex::new(false),
            }),
        }
    }

    pub fn set_event_handler(&self, handler: Option<NetworkRuntimeEventHandler>) {
        *self
            .inner
            .event_handler
            .lock()
            .expect("network runtime event handler poisoned") = handler;
    }

    pub(super) fn emit_event(&self, event: NetworkRuntimeEvent) {
        let handler = self
            .inner
            .event_handler
            .lock()
            .expect("network runtime event handler poisoned")
            .clone();
        if let Some(handler) = handler {
            handler(event);
        }
    }

    pub(super) fn is_closing(&self) -> bool {
        *self
            .inner
            .closing
            .lock()
            .expect("network runtime closing poisoned")
    }
}

impl Default for NetworkRuntime {
    fn default() -> Self {
        Self::new()
    }
}
