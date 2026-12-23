use std::sync::Arc;
use std::time::Duration;

use crate::connection::Connection;
use crate::connection::Control;
use crate::diagnostics::ConnectionDiagnosticSnapshot;
use crate::error::NetworkClientError;
use crate::protocol;
use crate::transport;
use crate::types::ServerUrl;
use crate::types::SessionCloseReason;
use crate::types::SessionMetadata;

pub mod frames {
    pub use crate::protocol::*;
}

const PROBE_OWNER_ID: u64 = u64::MAX;
const CONTROL_TIMEOUT: Duration = Duration::from_secs(5);

pub use crate::connection::AuthGrant;

#[derive(Clone)]
pub struct ProbeSession {
    connection: Arc<Connection>,
    wire_session_id: u64,
    owner_id: u64,
}

impl std::fmt::Debug for ProbeSession {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("ProbeSession")
            .field("wire_session_id", &self.wire_session_id)
            .finish()
    }
}

impl ProbeSession {
    fn control(&self) -> Control<'_> {
        Control {
            connection: &self.connection,
            session_id: self.wire_session_id,
            owner_id: self.owner_id,
            timeout: CONTROL_TIMEOUT,
            cancel: None,
        }
    }

    pub const fn session_id(&self) -> u64 {
        self.wire_session_id
    }
}

pub use crate::protocol::CompactRenegotiateResponse as CompactRenegotiateResult;

pub struct ProbeConnection {
    connection: Arc<Connection>,
}

impl ProbeConnection {
    pub fn connect(server_url: &ServerUrl) -> Result<Self, NetworkClientError> {
        let transport = transport::bootstrap(server_url)?;
        let connection = Connection::start(
            std::sync::Weak::new(),
            1,
            transport,
            crate::connection::ConnectionConfig::default(),
        )?;
        Ok(Self { connection })
    }

    pub fn is_connected(&self) -> bool {
        self.connection.is_alive()
    }

    pub fn phase_name(&self) -> &'static str {
        if self.connection.is_alive() {
            "connected"
        } else {
            "closed"
        }
    }

    pub fn connection_diagnostic_snapshot(&self) -> ConnectionDiagnosticSnapshot {
        self.connection.diagnostic_snapshot()
    }

    pub fn authenticate(&self, claim_code: &str) -> Result<AuthGrant, NetworkClientError> {
        let credentials = crate::AuthCredentials::from_claim_code(claim_code)?;
        let _lane = self
            .connection
            .acquire_open_lane(|| !self.connection.is_alive())?;
        self.connection
            .authenticate(&credentials, PROBE_OWNER_ID, CONTROL_TIMEOUT, None)
    }

    pub fn open_session(&self, auth: &AuthGrant) -> Result<ProbeSession, NetworkClientError> {
        let _lane = self
            .connection
            .acquire_open_lane(|| !self.connection.is_alive())?;
        let owner_id = self.connection.allocate_owner_id();
        let wire_session_id =
            self.connection
                .open_session(auth, owner_id, None, CONTROL_TIMEOUT, None)?;
        Ok(ProbeSession {
            connection: Arc::clone(&self.connection),
            wire_session_id,
            owner_id,
        })
    }

    pub fn renegotiate_compact(
        &self,
        session: &ProbeSession,
        versions: &[u16],
    ) -> Result<CompactRenegotiateResult, NetworkClientError> {
        let offer = protocol::CompactOffer::new(versions)?;
        Ok(session.control().negotiate(&offer)?)
    }

    pub fn resume(&self, session: &ProbeSession) -> Result<(), NetworkClientError> {
        Ok(session.control().resume()?)
    }

    pub fn pause(&self, session: &ProbeSession) -> Result<(), NetworkClientError> {
        Ok(session.control().pause(None)?)
    }

    pub fn describe(&self, session: &ProbeSession) -> Result<SessionMetadata, NetworkClientError> {
        Ok(session.control().describe()?)
    }

    pub fn close_session(
        &self,
        session: &ProbeSession,
        reason: SessionCloseReason,
    ) -> Result<(), NetworkClientError> {
        session
            .connection
            .evict_owner(session.owner_id, NetworkClientError::SessionUnavailable);
        session
            .connection
            .unregister_wire_session(session.wire_session_id, session.owner_id);
        if session.connection.is_alive() {
            session.connection.send_notice(
                session.owner_id,
                session.wire_session_id,
                reason,
                Some(Duration::from_secs(1)),
            )?;
        }
        Ok(())
    }

    pub fn close_connection(&self) {
        self.connection.shutdown_and_join();
    }
}

impl Drop for ProbeConnection {
    fn drop(&mut self) {
        self.connection.shutdown_and_join();
    }
}
