//! Session-scoped control transactions shared by the runtime and probe.
use super::{Connection, ExpectedSession, Priority, RequestObserver, RequestSpec};
use crate::{NetworkClientError, SessionMetadata, protocol};
use std::{
    sync::{Arc, atomic::AtomicBool},
    time::Duration,
};

pub(crate) enum ControlError {
    Request(NetworkClientError),
    Response(NetworkClientError),
}

#[cfg(feature = "probe")]
impl From<ControlError> for NetworkClientError {
    fn from(value: ControlError) -> Self {
        match value {
            ControlError::Request(error) | ControlError::Response(error) => error,
        }
    }
}

pub(crate) struct Control<'a> {
    pub connection: &'a Connection,
    pub session_id: u64,
    pub owner_id: u64,
    pub timeout: Duration,
    pub cancel: Option<&'a AtomicBool>,
}

impl Control<'_> {
    pub(crate) fn resume(&self) -> Result<(), ControlError> {
        self.request(protocol::OP_SESSION_RESUME, &[], None)
            .map(drop)
    }

    pub(crate) fn pause(
        &self,
        observer: Option<Arc<dyn RequestObserver>>,
    ) -> Result<(), ControlError> {
        self.request(protocol::OP_SESSION_PAUSE, &[], observer)
            .map(drop)
    }

    pub(crate) fn describe(&self) -> Result<SessionMetadata, ControlError> {
        let body = self.request(protocol::OP_SESSION_DESCRIBE, &[], None)?;
        protocol::parse_session_describe_response(&body).map_err(ControlError::Response)
    }

    pub(crate) fn negotiate(
        &self,
        offer: &protocol::CompactOffer<'_>,
    ) -> Result<protocol::CompactRenegotiateResponse, ControlError> {
        let body = self.request(protocol::OP_COMPACT_RENEGOTIATE, &offer.body, None)?;
        offer.parse_response(&body).map_err(ControlError::Response)
    }

    fn request(
        &self,
        op_code: u8,
        body: &[u8],
        observer: Option<Arc<dyn RequestObserver>>,
    ) -> Result<Vec<u8>, ControlError> {
        let pause = op_code == protocol::OP_SESSION_PAUSE;
        let response = self
            .connection
            .request(RequestSpec {
                op_code,
                session_id: self.session_id,
                body,
                priority: if pause {
                    Priority::Normal
                } else {
                    Priority::Urgent
                },
                expected_session: ExpectedSession::Fixed(self.session_id),
                timeout: (!pause).then_some(self.timeout),
                owner_id: self.owner_id,
                observer,
                session_observer: None,
                cancel: self.cancel,
                metadata: None,
            })
            .map_err(ControlError::Request)?;
        let name = match op_code {
            protocol::OP_SESSION_PAUSE => "session_pause",
            protocol::OP_SESSION_RESUME => "session_resume",
            protocol::OP_COMPACT_RENEGOTIATE => "compact_renegotiate",
            protocol::OP_SESSION_DESCRIBE => "session_describe",
            _ => unreachable!("non-control opcode"),
        };
        if response.status() != protocol::STATUS_OK {
            return Err(ControlError::Response(protocol::status_error(
                response.status(),
                name,
            )));
        }
        if matches!(
            op_code,
            protocol::OP_SESSION_PAUSE | protocol::OP_SESSION_RESUME
        ) && !response.body.is_empty()
        {
            return Err(ControlError::Response(NetworkClientError::Protocol(
                format!("{} response body must be empty", name.replace('_', " ")),
            )));
        }
        Ok(response.body)
    }
}
