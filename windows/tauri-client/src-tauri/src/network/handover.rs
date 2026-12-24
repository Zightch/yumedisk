//! Shared network-disk session handover primitives.
//!
//! Drafts, browser import confirmation and invalid-disk recovery all follow the
//! same session lifecycle: reuse a usable Auto session or rebuild a terminal
//! one, verify the remote disk identity, and close only sessions created by the
//! current attempt when a later step fails.

use std::sync::Arc;
use std::sync::Mutex;

use compact::CompactSession;
use network_core::DiskSession;
use network_core::LogicalSessionId;
use network_core::NetworkClientError;
use network_core::ServerUrl;
use network_core::SessionLifecycleState;
use network_core::SessionMetadata;

use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkDiskKey;
use crate::state::network_client::OpenedNetworkDiskSession;

use super::lock_network_client;
use super::session_ops;

#[derive(Debug, Clone)]
pub struct ExistingHandoverSession {
    pub logical_session_id: LogicalSessionId,
    pub session: DiskSession,
    pub metadata: SessionMetadata,
    pub compact: Arc<CompactSession>,
}

impl From<OpenedNetworkDiskSession> for ExistingHandoverSession {
    fn from(opened: OpenedNetworkDiskSession) -> Self {
        Self {
            logical_session_id: opened.logical_session_id,
            session: opened.session,
            metadata: opened.metadata,
            compact: opened.compact,
        }
    }
}

#[derive(Debug)]
pub enum HandoverError {
    Open(NetworkClientError),
    Unusable(NetworkClientError),
}

#[derive(Debug)]
pub struct HandoverSession {
    pub logical_session_id: LogicalSessionId,
    pub key: NetworkDiskKey,
    pub session: DiskSession,
    pub metadata: SessionMetadata,
    pub compact: Arc<CompactSession>,
    created: bool,
}

impl HandoverSession {
    pub fn reused(
        key: NetworkDiskKey,
        existing: ExistingHandoverSession,
    ) -> Result<Self, HandoverError> {
        existing
            .session
            .ensure_usable()
            .map_err(HandoverError::Unusable)?;
        Ok(Self {
            logical_session_id: existing.logical_session_id,
            key,
            session: existing.session,
            metadata: existing.metadata,
            compact: existing.compact,
            created: false,
        })
    }

    pub fn is_created(&self) -> bool {
        self.created
    }

    pub fn close_if_created(&self) {
        if self.created {
            let _ = self.session.close();
        }
    }

    pub fn into_opened(self) -> OpenedNetworkDiskSession {
        OpenedNetworkDiskSession {
            logical_session_id: self.logical_session_id,
            key: self.key,
            session: self.session,
            metadata: self.metadata,
            compact: self.compact,
        }
    }
}

/// 提交草稿项或确认导入时使用：可用的现有会话直接复用，已关闭或已终结的
/// 会话用保存的领盘码重建一次；正在重连或不可用但未终结的现有会话不重建。
pub fn reuse_or_rebuild_for_handover(
    network_client_mutex: &Mutex<NetworkClientState>,
    server_url: &ServerUrl,
    remote_disk_id: &str,
    auth_material: &str,
    compression_enabled: bool,
    existing: ExistingHandoverSession,
) -> Result<HandoverSession, HandoverError> {
    let key = NetworkDiskKey::new(server_url.to_string(), remote_disk_id);
    if is_terminal_session(&existing.session) {
        let _ = existing.session.close();
        return open_new_handover_session(
            network_client_mutex,
            server_url.clone(),
            remote_disk_id,
            auth_material,
            compression_enabled,
        )
        .map_err(HandoverError::Open);
    }

    HandoverSession::reused(key, existing)
}

/// 新建 Auto session 并校验服务端返回的远端盘身份与预期一致。
pub fn open_new_handover_session(
    network_client_mutex: &Mutex<NetworkClientState>,
    server_url: ServerUrl,
    expected_remote_disk_id: &str,
    auth_material: &str,
    compression_enabled: bool,
) -> Result<HandoverSession, NetworkClientError> {
    let opened = session_ops::open_session(
        network_client_mutex,
        server_url.clone(),
        auth_material,
        compression_enabled,
    )?;
    if opened.disk_id != expected_remote_disk_id {
        let _ = opened.session.close();
        return Err(NetworkClientError::UnauthorizedDisk {
            disk_id: opened.disk_id,
        });
    }

    Ok(HandoverSession {
        logical_session_id: opened.logical_session_id,
        key: NetworkDiskKey::new(server_url.to_string(), expected_remote_disk_id),
        session: opened.session,
        metadata: opened.metadata,
        compact: opened.compact,
        created: true,
    })
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SessionAvailability {
    Usable,
    Reconnecting,
    Unusable,
}

pub fn is_terminal_session(session: &DiskSession) -> bool {
    matches!(
        session.status().lifecycle,
        SessionLifecycleState::Closed | SessionLifecycleState::Terminal
    )
}

/// 判断已登记的 Auto session 能否直接复用；不可用但未终结的会话视为重连中。
pub fn session_availability(session: &DiskSession) -> SessionAvailability {
    if session.ensure_usable().is_ok() {
        return SessionAvailability::Usable;
    }
    if is_terminal_session(session) {
        return SessionAvailability::Unusable;
    }
    SessionAvailability::Reconnecting
}

/// 从 opened 表摘除指定逻辑会话并关闭其句柄，供挂载失效与恢复清理共用。
pub fn discard_opened_session(
    network_client_mutex: &Mutex<NetworkClientState>,
    key: &NetworkDiskKey,
    logical_session_id: LogicalSessionId,
) {
    let removed = {
        let mut network_client = lock_network_client(network_client_mutex);
        network_client.remove_opened_session_if_logical_id(key, logical_session_id)
    };
    if let Some(removed) = removed {
        let _ = removed.session.close();
    }
}

pub fn close_session_handles(sessions: &[DiskSession]) {
    for session in sessions {
        let _ = session.close();
    }
}
