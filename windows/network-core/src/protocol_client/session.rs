use super::error::ProtocolClientError;
use super::wire::{
    BACKEND_ID_BYTES, COMPACT_RENEGOTIATE_RESPONSE_HEADER_BYTES, ClientOperationCode, FLAG_NOTICE,
    HEADER_LEN, HEADER_SIZE, MAX_COMPACT_VERSIONS, PROTOCOL_VERSION, ProtocolHeader,
    ProtocolStatusCode, SESSION_CLOSE_NOTICE_BYTES, SESSION_DESCRIBE_RESPONSE_BYTES,
    SESSION_FLAG_READ_ONLY, SESSION_OPEN_WARNING_NO_COMMON, SESSION_OPEN_WARNING_NONE,
    decode_success_response, parse_header, validate_non_zero_session_id,
};

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionOpenRequest {
    pub auth_id: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionOpenResponse {
    pub session_id: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionPauseRequest {
    pub session_id: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionPauseResponse {
    pub session_id: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionResumeRequest {
    pub session_id: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionResumeResponse {
    pub session_id: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CompactRenegotiateRequest {
    pub session_id: u64,
    pub compact_versions: Vec<u16>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CompactRenegotiateResponse {
    pub session_id: u64,
    pub selected_compact_version: u16,
    pub server_compact_versions: Vec<u16>,
    pub warning: u8,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionDescribeRequest {
    pub session_id: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionDescribeResponse {
    pub session_id: u64,
    pub disk_size_bytes: u64,
    pub read_only: bool,
    pub backend_id: [u8; BACKEND_ID_BYTES],
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ConnHeartbeatRequest;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ConnHeartbeatResponse;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionCloseNotice {
    pub session_id: u64,
    pub reason_code: u16,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionDataChangedNotice {
    pub session_id: u64,
}

impl SessionOpenRequest {
    pub fn encode_request(&self, request_id: u64) -> Result<Vec<u8>, ProtocolClientError> {
        if self.auth_id == 0 {
            return Err(ProtocolClientError::InvalidBody("auth_id"));
        }
        Ok(
            ProtocolHeader::new_request(ClientOperationCode::SessionOpen, request_id, 0)?
                .encode(&self.auth_id.to_be_bytes()),
        )
    }
}

impl SessionOpenResponse {
    pub fn decode_response(
        payload: &[u8],
        expected_request_id: u64,
    ) -> Result<Self, ProtocolClientError> {
        let (header, body) = decode_success_response(
            payload,
            ClientOperationCode::SessionOpen,
            expected_request_id,
            None,
        )?;
        if header.session_id == 0 {
            return Err(ProtocolClientError::UnexpectedSessionId {
                expected: None,
                actual: 0,
            });
        }
        if !body.is_empty() {
            return Err(ProtocolClientError::InvalidBody(
                "session_open_response_body",
            ));
        }
        Ok(Self {
            session_id: header.session_id,
        })
    }
}

impl SessionPauseRequest {
    pub fn encode_request(&self, request_id: u64) -> Result<Vec<u8>, ProtocolClientError> {
        validate_non_zero_session_id(self.session_id)?;
        Ok(ProtocolHeader::new_request(
            ClientOperationCode::SessionPause,
            request_id,
            self.session_id,
        )?
        .encode(&[]))
    }
}

impl SessionPauseResponse {
    pub fn decode_response(
        payload: &[u8],
        expected_request_id: u64,
        expected_session_id: u64,
    ) -> Result<Self, ProtocolClientError> {
        let (_, body) = decode_success_response(
            payload,
            ClientOperationCode::SessionPause,
            expected_request_id,
            Some(expected_session_id),
        )?;
        if !body.is_empty() {
            return Err(ProtocolClientError::InvalidBody(
                "session_pause_response_body",
            ));
        }
        Ok(Self {
            session_id: expected_session_id,
        })
    }
}

impl SessionResumeRequest {
    pub fn encode_request(&self, request_id: u64) -> Result<Vec<u8>, ProtocolClientError> {
        validate_non_zero_session_id(self.session_id)?;
        Ok(ProtocolHeader::new_request(
            ClientOperationCode::SessionResume,
            request_id,
            self.session_id,
        )?
        .encode(&[]))
    }
}

impl SessionResumeResponse {
    pub fn decode_response(
        payload: &[u8],
        expected_request_id: u64,
        expected_session_id: u64,
    ) -> Result<Self, ProtocolClientError> {
        let (_, body) = decode_success_response(
            payload,
            ClientOperationCode::SessionResume,
            expected_request_id,
            Some(expected_session_id),
        )?;
        if !body.is_empty() {
            return Err(ProtocolClientError::InvalidBody(
                "session_resume_response_body",
            ));
        }
        Ok(Self {
            session_id: expected_session_id,
        })
    }
}

impl CompactRenegotiateRequest {
    pub fn encode_request(&self, request_id: u64) -> Result<Vec<u8>, ProtocolClientError> {
        validate_non_zero_session_id(self.session_id)?;
        if !compact::validate_versions(&self.compact_versions) {
            return Err(ProtocolClientError::InvalidBody("compact_versions"));
        }
        let mut body = Vec::with_capacity(1 + self.compact_versions.len() * 2);
        body.push(self.compact_versions.len() as u8);
        for version in &self.compact_versions {
            body.extend_from_slice(&version.to_be_bytes());
        }
        Ok(ProtocolHeader::new_request(
            ClientOperationCode::CompactRenegotiate,
            request_id,
            self.session_id,
        )?
        .encode(&body))
    }
}

impl CompactRenegotiateResponse {
    pub fn decode_response(
        payload: &[u8],
        expected_request_id: u64,
        expected_session_id: u64,
    ) -> Result<Self, ProtocolClientError> {
        let (_, body) = decode_success_response(
            payload,
            ClientOperationCode::CompactRenegotiate,
            expected_request_id,
            Some(expected_session_id),
        )?;
        if body.len() < COMPACT_RENEGOTIATE_RESPONSE_HEADER_BYTES {
            return Err(ProtocolClientError::InvalidBody(
                "compact_renegotiate_response_body",
            ));
        }
        let selected_compact_version = u16::from_be_bytes([body[0], body[1]]);
        let count = body[2] as usize;
        let warning = body[3];
        if count == 0
            || count > MAX_COMPACT_VERSIONS
            || (warning != SESSION_OPEN_WARNING_NONE && warning != SESSION_OPEN_WARNING_NO_COMMON)
            || body.len() != COMPACT_RENEGOTIATE_RESPONSE_HEADER_BYTES + count * 2
        {
            return Err(ProtocolClientError::InvalidBody(
                "compact_renegotiate_response_body",
            ));
        }
        let mut server_compact_versions = Vec::with_capacity(count);
        for index in 0..count {
            let offset = COMPACT_RENEGOTIATE_RESPONSE_HEADER_BYTES + index * 2;
            server_compact_versions.push(u16::from_be_bytes([body[offset], body[offset + 1]]));
        }
        if !compact::validate_versions(&server_compact_versions) {
            return Err(ProtocolClientError::InvalidBody("compact_versions"));
        }
        if selected_compact_version != 0
            && !server_compact_versions.contains(&selected_compact_version)
        {
            return Err(ProtocolClientError::InvalidBody("selected_compact_version"));
        }
        if warning == SESSION_OPEN_WARNING_NO_COMMON && selected_compact_version != 0 {
            return Err(ProtocolClientError::InvalidBody("session_open_warning"));
        }
        Ok(Self {
            session_id: expected_session_id,
            selected_compact_version,
            server_compact_versions,
            warning,
        })
    }
}

impl SessionDescribeRequest {
    pub fn encode_request(&self, request_id: u64) -> Result<Vec<u8>, ProtocolClientError> {
        validate_non_zero_session_id(self.session_id)?;
        Ok(ProtocolHeader::new_request(
            ClientOperationCode::SessionDescribe,
            request_id,
            self.session_id,
        )?
        .encode(&[]))
    }
}

impl SessionDescribeResponse {
    pub fn decode_response(
        payload: &[u8],
        expected_request_id: u64,
        expected_session_id: u64,
    ) -> Result<Self, ProtocolClientError> {
        let (_, body) = decode_success_response(
            payload,
            ClientOperationCode::SessionDescribe,
            expected_request_id,
            Some(expected_session_id),
        )?;
        if body.len() != SESSION_DESCRIBE_RESPONSE_BYTES {
            return Err(ProtocolClientError::InvalidBody(
                "session_describe_response_len",
            ));
        }

        let disk_size_bytes =
            u64::from_be_bytes(body[0..8].try_into().expect("slice length fixed"));
        let session_flags = u16::from_be_bytes(body[8..10].try_into().expect("slice length fixed"));
        let reserved = u16::from_be_bytes(body[10..12].try_into().expect("slice length fixed"));

        if reserved != 0 {
            return Err(ProtocolClientError::InvalidBody(
                "session_describe_reserved",
            ));
        }
        if session_flags & !SESSION_FLAG_READ_ONLY != 0 {
            return Err(ProtocolClientError::InvalidBody("session_flags"));
        }
        if disk_size_bytes == 0 {
            return Err(ProtocolClientError::InvalidBody("disk_size_bytes"));
        }
        let mut backend_id = [0u8; BACKEND_ID_BYTES];
        backend_id.copy_from_slice(&body[12..28]);

        Ok(Self {
            session_id: expected_session_id,
            disk_size_bytes,
            read_only: session_flags & SESSION_FLAG_READ_ONLY != 0,
            backend_id,
        })
    }
}

impl ConnHeartbeatRequest {
    pub fn encode_request(&self, request_id: u64) -> Result<Vec<u8>, ProtocolClientError> {
        Ok(
            ProtocolHeader::new_request(ClientOperationCode::ConnHeartbeat, request_id, 0)?
                .encode(&[]),
        )
    }
}

impl ConnHeartbeatResponse {
    pub fn decode_response(
        payload: &[u8],
        expected_request_id: u64,
    ) -> Result<Self, ProtocolClientError> {
        let (_, body) = decode_success_response(
            payload,
            ClientOperationCode::ConnHeartbeat,
            expected_request_id,
            Some(0),
        )?;
        if !body.is_empty() {
            return Err(ProtocolClientError::InvalidBody(
                "conn_heartbeat_response_body",
            ));
        }
        Ok(Self)
    }
}

impl SessionCloseNotice {
    pub fn encode_notice(&self) -> Result<Vec<u8>, ProtocolClientError> {
        validate_non_zero_session_id(self.session_id)?;
        if self.reason_code == 0 {
            return Err(ProtocolClientError::InvalidBody(
                "session_close_reason_code",
            ));
        }

        Ok(ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_LEN,
            op_code: ClientOperationCode::SessionCloseNotice,
            flags: FLAG_NOTICE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: 0,
            session_id: self.session_id,
        }
        .encode(&self.reason_code.to_be_bytes()))
    }

    pub fn decode_notice(payload: &[u8]) -> Result<Self, ProtocolClientError> {
        let header = parse_header(payload)?;
        if header.flags != FLAG_NOTICE {
            return Err(ProtocolClientError::UnexpectedFlags {
                expected: FLAG_NOTICE,
                actual: header.flags,
            });
        }
        if header.reserved != 0 {
            return Err(ProtocolClientError::ReservedNonZero(header.reserved));
        }
        if header.op_code != ClientOperationCode::SessionCloseNotice {
            return Err(ProtocolClientError::UnexpectedOpCode {
                expected: Some(ClientOperationCode::SessionCloseNotice),
                actual: header.op_code as u8,
            });
        }
        if header.status_code != ProtocolStatusCode::Ok {
            return Err(ProtocolClientError::InvalidBody("notice_status_code"));
        }
        if header.request_id != 0 || header.session_id == 0 {
            return Err(ProtocolClientError::InvalidBody(
                "session_close_notice_header",
            ));
        }
        let body = &payload[HEADER_SIZE..];
        if body.len() != SESSION_CLOSE_NOTICE_BYTES {
            return Err(ProtocolClientError::InvalidBody("session_close_notice_len"));
        }
        let reason_code = u16::from_be_bytes(body.try_into().expect("slice length fixed"));
        Ok(Self {
            session_id: header.session_id,
            reason_code,
        })
    }
}

impl SessionDataChangedNotice {
    pub fn decode_notice(payload: &[u8]) -> Result<Self, ProtocolClientError> {
        let header = parse_header(payload)?;
        if header.flags != FLAG_NOTICE {
            return Err(ProtocolClientError::UnexpectedFlags {
                expected: FLAG_NOTICE,
                actual: header.flags,
            });
        }
        if header.reserved != 0 {
            return Err(ProtocolClientError::ReservedNonZero(header.reserved));
        }
        if header.op_code != ClientOperationCode::SessionDataChangedNotice {
            return Err(ProtocolClientError::UnexpectedOpCode {
                expected: Some(ClientOperationCode::SessionDataChangedNotice),
                actual: header.op_code as u8,
            });
        }
        if header.status_code != ProtocolStatusCode::Ok {
            return Err(ProtocolClientError::InvalidBody("notice_status_code"));
        }
        if header.request_id != 0 || header.session_id == 0 {
            return Err(ProtocolClientError::InvalidBody(
                "session_data_changed_notice_header",
            ));
        }
        let body = &payload[HEADER_SIZE..];
        if !body.is_empty() {
            return Err(ProtocolClientError::InvalidBody(
                "session_data_changed_notice_len",
            ));
        }
        Ok(Self {
            session_id: header.session_id,
        })
    }
}
