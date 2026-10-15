//! Serializable snapshot of a reconnectable session's recovery state.

use crate::error::NetworkClientError;

use super::SessionBinding;

#[derive(Debug, Default)]
pub(crate) struct ReconnectSnapshot {
    pub(crate) phase: u8,
    pub(crate) generation: u64,
    pub(crate) attempt_count: u64,
    pub(crate) blocked_io: u64,
    pub(crate) session_id: u64,
    pub(crate) connection: Option<SessionBinding>,
    pub(crate) terminal_error: Option<NetworkClientError>,
}
