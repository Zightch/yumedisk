//! Session and auth grant state transitions on a gateway connection.

use super::support::encode_session_close_notice;
use super::*;

impl GatewayConnection {
    pub fn send_session_close_notice(
        &self,
        notice: SessionCloseNotice,
    ) -> Result<(), NetworkClientError> {
        let payload = encode_session_close_notice(notice)?;
        self.send_urgent_control(payload)
    }

    pub(crate) fn send_session_close_notice_and_wait(
        &self,
        notice: SessionCloseNotice,
    ) -> Result<(), NetworkClientError> {
        let id = notice.session_id;
        let payload = encode_session_close_notice(notice)?;
        self.clear_session(id);
        self.send_urgent_control_and_wait(payload, SESSION_CLOSE_FLUSH_TIMEOUT)
    }

    pub(crate) fn pending_request_count(&self) -> usize {
        self.pending_requests
            .lock()
            .expect("pending_requests poisoned")
            .len()
    }

    pub(crate) fn begin_auth(&self) -> Result<(), NetworkClientError> {
        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        if lifecycle.closed || lifecycle.auth_in_flight || lifecycle.open_in_flight {
            return Err(NetworkClientError::InvalidState("auth_start"));
        }

        lifecycle.auth_in_flight = true;
        Ok(())
    }

    pub(crate) fn fail_auth(&self) {
        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        lifecycle.auth_in_flight = false;
    }

    pub(crate) fn finish_auth(&self) -> Result<(), NetworkClientError> {
        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        if lifecycle.closed || !lifecycle.auth_in_flight || lifecycle.open_in_flight {
            return Err(NetworkClientError::InvalidState("auth_finish"));
        }

        lifecycle.auth_in_flight = false;
        Ok(())
    }

    pub(crate) fn begin_session_open(&self) -> Result<(), NetworkClientError> {
        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        if lifecycle.closed || lifecycle.auth_in_flight || lifecycle.open_in_flight {
            return Err(NetworkClientError::InvalidState("session_open"));
        }

        lifecycle.open_in_flight = true;
        Ok(())
    }

    pub(crate) fn finish_session_open(&self, session_id: u64) -> Result<(), NetworkClientError> {
        if session_id == 0 {
            return Err(NetworkClientError::InvalidArgument("session_id"));
        }

        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        if lifecycle.closed || !lifecycle.open_in_flight || lifecycle.auth_in_flight {
            return Err(NetworkClientError::InvalidState("session_open"));
        }

        lifecycle.open_in_flight = false;
        lifecycle.active_sessions.insert(session_id);
        Ok(())
    }

    pub(crate) fn finish_session_open_with_compact_version(
        &self,
        session_id: u64,
        compact_version: u16,
    ) -> Result<(), NetworkClientError> {
        self.finish_session_open(session_id)?;
        self.lifecycle
            .lock()
            .expect("lifecycle poisoned")
            .session_compact_versions
            .insert(session_id, compact_version);
        Ok(())
    }

    pub(crate) fn set_session_compact_version(
        &self,
        session_id: u64,
        compact_version: u16,
    ) -> bool {
        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        if !lifecycle.active_sessions.contains(&session_id) {
            return false;
        }
        lifecycle
            .session_compact_versions
            .insert(session_id, compact_version);
        true
    }

    pub(crate) fn session_compact_version(&self, session_id: u64) -> Option<u16> {
        self.lifecycle
            .lock()
            .expect("lifecycle poisoned")
            .session_compact_versions
            .get(&session_id)
            .copied()
    }

    pub(crate) fn register_auth_grant(
        &self,
        auth_id: u64,
        disk_id: String,
    ) -> Result<(), NetworkClientError> {
        if auth_id == 0 {
            return Err(NetworkClientError::InvalidArgument("auth_id"));
        }
        if disk_id.is_empty() {
            return Err(NetworkClientError::InvalidArgument("disk_id"));
        }

        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        if lifecycle.closed {
            return Err(NetworkClientError::InvalidState("connection_closed"));
        }
        lifecycle.auth_grants.insert(auth_id, disk_id);
        Ok(())
    }

    pub(crate) fn consume_auth_grant(&self, auth_id: u64) -> bool {
        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        if lifecycle.closed {
            return false;
        }
        lifecycle.auth_grants.remove(&auth_id).is_some()
    }

    pub fn discard_auth_grant(&self, auth_id: u64) -> bool {
        self.consume_auth_grant(auth_id)
    }

    pub(crate) fn auth_grant_count(&self) -> usize {
        self.lifecycle
            .lock()
            .expect("lifecycle poisoned")
            .auth_grants
            .len()
    }

    pub fn should_close_after_session_close(&self) -> bool {
        let lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        lifecycle.closed
            || (!lifecycle.auth_in_flight
                && !lifecycle.open_in_flight
                && lifecycle.active_sessions.is_empty()
                && lifecycle.auth_grants.is_empty())
    }

    pub(crate) fn fail_session_open(&self) {
        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        lifecycle.open_in_flight = false;
    }

    pub(crate) fn is_session_active(&self, session_id: u64) -> bool {
        self.lifecycle
            .lock()
            .expect("lifecycle poisoned")
            .active_sessions
            .contains(&session_id)
    }

    pub(crate) fn try_is_session_active(&self, session_id: u64) -> Option<bool> {
        match self.lifecycle.try_lock() {
            Ok(lifecycle) => Some(lifecycle.active_sessions.contains(&session_id)),
            Err(TryLockError::WouldBlock) => None,
            Err(TryLockError::Poisoned(error)) => {
                Some(error.into_inner().active_sessions.contains(&session_id))
            }
        }
    }

    pub(crate) fn clear_session(&self, session_id: u64) {
        self.end_session(session_id, NetworkClientError::SessionUnavailable);
    }

    pub(super) fn end_session(&self, session_id: u64, error: NetworkClientError) {
        {
            let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
            lifecycle.active_sessions.remove(&session_id);
            lifecycle.session_compact_versions.remove(&session_id);
        }
        self.outbound.discard_session(session_id);
        self.pending_requests
            .lock()
            .expect("pending_requests poisoned")
            .retain(|_, request| {
                if request.session_id != session_id {
                    return true;
                }
                let _ = request.response_tx.try_send(Err(error.clone()));
                false
            });
    }

    pub fn discard_session(&self, session_id: u64) {
        self.clear_session(session_id);
    }

    pub fn phase_name(&self) -> &'static str {
        let lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        if lifecycle.auth_in_flight {
            "auth-pending"
        } else if lifecycle.open_in_flight {
            "session-open-pending"
        } else {
            "idle"
        }
    }

    pub(super) fn active_session_count(&self) -> usize {
        self.lifecycle
            .lock()
            .expect("lifecycle poisoned")
            .active_sessions
            .len()
    }

    pub(super) fn reset_lifecycle(&self) {
        let mut lifecycle = self.lifecycle.lock().expect("lifecycle poisoned");
        lifecycle.closed = true;
        lifecycle.auth_in_flight = false;
        lifecycle.open_in_flight = false;
        lifecycle.active_sessions.clear();
        lifecycle.session_compact_versions.clear();
        lifecycle.auth_grants.clear();
    }
}
