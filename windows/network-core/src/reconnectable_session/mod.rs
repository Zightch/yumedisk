//! One physical connection generation (`GatewayRuntime`), the recovery
//! coordinator that owns logical-session recovery for it, and the reconnectable
//! `ReconnectSession` that a disk session is built on.
//!
//! Layering: `runtime` owns generation/lifecycle, `handlers` owns handler
//! registration and notice dispatch, `coordinator` owns the recovery worker,
//! `session` owns one reconnectable logical session.

mod coordinator;
mod handlers;
mod runtime;
mod session;
mod snapshot;

#[cfg(test)]
mod tests;

use std::sync::Arc;
use std::time::Duration;

use crate::gateway_connection::GatewayConnection;

pub(crate) const RECONNECT_STATE_ONLINE: u8 = 0;
pub(crate) const RECONNECT_STATE_SUSPENDED: u8 = 1;
pub(crate) const RECONNECT_STATE_RECONNECTING: u8 = 2;
pub(crate) const RECONNECT_STATE_TERMINAL: u8 = 3;
pub(crate) const RECONNECT_STATE_CLOSING: u8 = 4;

#[cfg(not(test))]
const RECONNECT_INITIAL_BACKOFF: Duration = Duration::from_millis(250);
#[cfg(test)]
const RECONNECT_INITIAL_BACKOFF: Duration = Duration::from_millis(10);
#[cfg(not(test))]
const RECONNECT_MAX_BACKOFF: Duration = Duration::from_secs(5);
#[cfg(test)]
const RECONNECT_MAX_BACKOFF: Duration = Duration::from_millis(100);

#[derive(Debug, Clone)]
pub(crate) struct SessionBinding {
    pub(crate) connection: Arc<GatewayConnection>,
    pub(crate) session_id: u64,
    pub(crate) generation: u64,
}

pub use self::runtime::GatewayRuntime;
pub(crate) use self::session::ReconnectSession;
