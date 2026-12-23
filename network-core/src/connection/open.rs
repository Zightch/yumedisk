//! Connection-scoped authentication grants and wire session creation.
use super::{Connection, ExpectedSession, Priority, RequestSpec, SessionObserver};
use crate::{
    AuthCredentials, NetworkClientError, SessionCloseReason, diagnostics::NetworkDisconnectReason,
    error::is_control_timeout_error, protocol,
};
use ring::hmac;
use std::{
    sync::{
        Arc, Weak,
        atomic::{AtomicBool, Ordering},
    },
    time::Duration,
};

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AuthGrant {
    disk_id: String,
    auth_id: u64,
}

impl AuthGrant {
    pub fn disk_id(&self) -> &str {
        &self.disk_id
    }

    pub const fn auth_id(&self) -> u64 {
        self.auth_id
    }
}

impl Connection {
    fn open_request(
        self: &Arc<Self>,
        spec: RequestSpec<'_>,
        operation: &'static str,
    ) -> Result<super::Response, NetworkClientError> {
        self.request(spec).map_err(|error| {
            if !is_control_timeout_error(&error) {
                return error;
            }
            let error = NetworkClientError::Transport(format!("{operation} timed out"));
            self.fail_with_error(NetworkDisconnectReason::Transport, error.clone());
            error
        })
    }

    pub(crate) fn authenticate(
        self: &Arc<Self>,
        credentials: &AuthCredentials,
        owner_id: u64,
        timeout: Duration,
        cancel: Option<&AtomicBool>,
    ) -> Result<AuthGrant, NetworkClientError> {
        self.auth_in_flight.store(true, Ordering::Release);
        let result = self.authenticate_inner(credentials, owner_id, timeout, cancel);
        self.auth_in_flight.store(false, Ordering::Release);
        result
    }

    fn authenticate_inner(
        self: &Arc<Self>,
        credentials: &AuthCredentials,
        owner_id: u64,
        timeout: Duration,
        cancel: Option<&AtomicBool>,
    ) -> Result<AuthGrant, NetworkClientError> {
        let disk_id_bytes = credentials.disk_id_bytes()?;
        let disk_id = credentials.disk_id().to_owned();
        let start_body = protocol::build_auth_start_body(disk_id_bytes);
        let auth = |op_code, body: &[u8], name| {
            let response = self.open_request(
                RequestSpec {
                    op_code,
                    session_id: 0,
                    body,
                    priority: Priority::Urgent,
                    expected_session: ExpectedSession::Fixed(0),
                    timeout: Some(timeout),
                    owner_id,
                    observer: None,
                    session_observer: None,
                    cancel,
                    metadata: None,
                },
                name,
            )?;
            if response.status() != protocol::STATUS_OK {
                return Err(protocol::map_auth_status(response.status(), &disk_id, name));
            }
            Ok(response.body)
        };
        let invalid = |error: &NetworkClientError| {
            self.fail_with_error(NetworkDisconnectReason::Protocol, error.clone());
        };
        let start = auth(protocol::OP_AUTH_START, &start_body, "auth_start")?;
        let challenge = protocol::parse_auth_start_response(&start).inspect_err(invalid)?;
        let key = hmac::Key::new(hmac::HMAC_SHA512, credentials.auth_verifier());
        let tag = hmac::sign(&key, &challenge.salt);
        let proof: [u8; 64] = tag
            .as_ref()
            .try_into()
            .map_err(|_| NetworkClientError::Crypto("auth proof length".to_owned()))?;
        let finish_body = protocol::build_auth_finish_body(&challenge.challenge_token, &proof)?;
        let finish = auth(protocol::OP_AUTH_FINISH, &finish_body, "auth_finish")?;
        let auth_id = protocol::parse_auth_finish_response(&finish).inspect_err(invalid)?;
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .auth_grants
            .insert(auth_id);
        Ok(AuthGrant { disk_id, auth_id })
    }

    pub(crate) fn open_session(
        self: &Arc<Self>,
        grant: &AuthGrant,
        owner_id: u64,
        session_observer: Option<Weak<dyn SessionObserver>>,
        timeout: Duration,
        cancel: Option<&AtomicBool>,
    ) -> Result<u64, NetworkClientError> {
        self.open_in_flight.store(true, Ordering::Release);
        let result = self.open_session_inner(grant, owner_id, session_observer, timeout, cancel);
        self.open_in_flight.store(false, Ordering::Release);
        result
    }

    fn open_session_inner(
        self: &Arc<Self>,
        grant: &AuthGrant,
        owner_id: u64,
        session_observer: Option<Weak<dyn SessionObserver>>,
        timeout: Duration,
        cancel: Option<&AtomicBool>,
    ) -> Result<u64, NetworkClientError> {
        let body = protocol::build_session_open_body(grant.auth_id())?;
        let result = self.open_request(
            RequestSpec {
                op_code: protocol::OP_SESSION_OPEN,
                session_id: 0,
                body: &body,
                priority: Priority::Urgent,
                expected_session: ExpectedSession::OpenNew,
                timeout: Some(timeout),
                owner_id,
                observer: None,
                session_observer,
                cancel,
                metadata: None,
            },
            "session_open",
        );
        self.remove_auth_grant(grant.auth_id());
        let response = result?;
        if response.status() != protocol::STATUS_OK {
            return Err(match response.status() {
                protocol::STATUS_AUTH_ID_INVALID | protocol::STATUS_AUTH_ID_EXPIRED => {
                    NetworkClientError::UnauthorizedDisk {
                        disk_id: grant.disk_id().to_owned(),
                    }
                }
                protocol::STATUS_INVALID_REQUEST => {
                    NetworkClientError::InvalidState("session_open")
                }
                other => protocol::status_error(other, "session_open"),
            });
        }
        if !response.body.is_empty() || response.header.session_id == 0 {
            let wire_session_id = response.header.session_id;
            if wire_session_id != 0 {
                self.evict_owner(owner_id, NetworkClientError::SessionUnavailable);
                self.unregister_wire_session(wire_session_id, owner_id);
                if self.is_alive() {
                    let _ = self.send_notice(
                        owner_id,
                        wire_session_id,
                        SessionCloseReason::ProtocolError,
                        Some(Duration::from_secs(1)),
                    );
                }
            }
            let error = NetworkClientError::Protocol(
                "session open response must carry a non-zero session id and empty body".to_owned(),
            );
            self.fail_with_error(NetworkDisconnectReason::Protocol, error.clone());
            return Err(error);
        }
        Ok(response.header.session_id)
    }

    pub(crate) fn remove_auth_grant(&self, auth_id: u64) {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .auth_grants
            .remove(&auth_id);
    }
}
