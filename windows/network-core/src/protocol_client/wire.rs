use super::error::ProtocolClientError;

pub const PROTOCOL_VERSION: u8 = 4;
pub const HEADER_LEN: u8 = 24;
pub const HEADER_SIZE: usize = 24;
pub const FLAG_RESPONSE: u8 = 1 << 0;
pub const FLAG_NOTICE: u8 = 1 << 1;

pub const DISK_ID_BYTES: usize = 16;
pub const AUTH_SALT_BYTES: usize = 16;
pub const AUTH_PROOF_BYTES: usize = 64;
pub const BACKEND_ID_BYTES: usize = 16;
pub const AUTH_CHALLENGE_TOKEN_MIN_BYTES: usize = 1;
pub const AUTH_ALGO_VERSION_V1: u8 = 1;
pub const AUTH_FINISH_RESPONSE_BYTES: usize = 8;
pub const SESSION_DESCRIBE_RESPONSE_BYTES: usize = 28;
pub const SESSION_OPEN_REQUEST_HEADER_BYTES: usize = 8;
pub const COMPACT_RENEGOTIATE_RESPONSE_HEADER_BYTES: usize = 4;
pub const MAX_COMPACT_VERSIONS: usize = 64;
pub const SESSION_OPEN_WARNING_NONE: u8 = 0;
pub const SESSION_OPEN_WARNING_NO_COMMON: u8 = 1;
pub const SESSION_CLOSE_NOTICE_BYTES: usize = 2;
pub const READ_AT_REQUEST_BODY_BYTES: usize = 12;
pub const WRITE_AT_REQUEST_HEADER_BYTES: usize = 13;
pub const READ_AT_RESPONSE_HEADER_BYTES: usize = 1;
pub const SESSION_FLAG_READ_ONLY: u16 = 1 << 0;
pub const IO_COMPRESS_RAW: u8 = 0;
pub const IO_COMPRESS_ZSTD_1: u8 = 1;
pub const IO_COMPRESS_ZSTD_3: u8 = 2;
pub const IO_COMPRESS_SOLID_BYTE: u8 = 255;
pub const MAX_DATA_PLANE_RAW_BYTES: u32 = 60 * 1024;
pub const SESSION_CLOSE_REASON_ROUTE_LOST: u16 = 1;
pub const SESSION_CLOSE_REASON_GATEWAY_SHUTDOWN: u16 = 2;
pub const SESSION_CLOSE_REASON_UPSTREAM_SESSION_CLOSED: u16 = 3;
pub const SESSION_CLOSE_REASON_CLIENT_CONNECTION_REPLACED: u16 = 4;
pub const SESSION_CLOSE_REASON_NORMAL_CLOSE: u16 = 5;
pub const SESSION_CLOSE_REASON_PROTOCOL_ERROR: u16 = 6;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum ClientOperationCode {
    AuthStart = 0x01,
    AuthFinish = 0x02,
    SessionOpen = 0x03,
    SessionDescribe = 0x04,
    SessionCloseNotice = 0x05,
    SessionDataChangedNotice = 0x06,
    SessionPause = 0x07,
    SessionResume = 0x08,
    CompactRenegotiate = 0x09,
    ReadAt = 0x10,
    WriteAt = 0x11,
    ConnHeartbeat = 0x12,
}

impl ClientOperationCode {
    pub fn from_u8(value: u8) -> Result<Self, ProtocolClientError> {
        match value {
            0x01 => Ok(Self::AuthStart),
            0x02 => Ok(Self::AuthFinish),
            0x03 => Ok(Self::SessionOpen),
            0x04 => Ok(Self::SessionDescribe),
            0x05 => Ok(Self::SessionCloseNotice),
            0x06 => Ok(Self::SessionDataChangedNotice),
            0x07 => Ok(Self::SessionPause),
            0x08 => Ok(Self::SessionResume),
            0x09 => Ok(Self::CompactRenegotiate),
            0x10 => Ok(Self::ReadAt),
            0x11 => Ok(Self::WriteAt),
            0x12 => Ok(Self::ConnHeartbeat),
            actual => Err(ProtocolClientError::UnexpectedOpCode {
                expected: None,
                actual,
            }),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ProtocolStatusCode {
    Ok,
    ErrProtocolVersion,
    ErrBadHeader,
    ErrBadBody,
    ErrInvalidRequest,
    ErrUnsupportedOp,
    ErrAuthFailed,
    ErrAuthExpired,
    ErrAuthChallengeInvalid,
    ErrAuthIdInvalid,
    ErrAuthIdExpired,
    ErrSessionUnavailable,
    ErrSessionOpenRejected,
    ErrCompressionVersionMismatch,
    ErrSessionPaused,
    ErrSessionActive,
    ErrIoOutOfRange,
    ErrIoTooLarge,
    ErrIoReadOnly,
    ErrIoFailed,
    Unknown(u16),
}

impl ProtocolStatusCode {
    pub fn code(self) -> u16 {
        match self {
            Self::Ok => 0x0000,
            Self::ErrProtocolVersion => 0x1001,
            Self::ErrBadHeader => 0x1002,
            Self::ErrBadBody => 0x1003,
            Self::ErrInvalidRequest => 0x1004,
            Self::ErrUnsupportedOp => 0x1005,
            Self::ErrAuthFailed => 0x1101,
            Self::ErrAuthExpired => 0x1102,
            Self::ErrAuthChallengeInvalid => 0x1103,
            Self::ErrAuthIdInvalid => 0x1104,
            Self::ErrAuthIdExpired => 0x1105,
            Self::ErrSessionUnavailable => 0x1201,
            Self::ErrSessionOpenRejected => 0x1202,
            Self::ErrCompressionVersionMismatch => 0x1203,
            Self::ErrSessionPaused => 0x1204,
            Self::ErrSessionActive => 0x1205,
            Self::ErrIoOutOfRange => 0x1301,
            Self::ErrIoTooLarge => 0x1302,
            Self::ErrIoReadOnly => 0x1303,
            Self::ErrIoFailed => 0x1304,
            Self::Unknown(code) => code,
        }
    }

    pub fn from_u16(value: u16) -> Self {
        match value {
            0x0000 => Self::Ok,
            0x1001 => Self::ErrProtocolVersion,
            0x1002 => Self::ErrBadHeader,
            0x1003 => Self::ErrBadBody,
            0x1004 => Self::ErrInvalidRequest,
            0x1005 => Self::ErrUnsupportedOp,
            0x1101 => Self::ErrAuthFailed,
            0x1102 => Self::ErrAuthExpired,
            0x1103 => Self::ErrAuthChallengeInvalid,
            0x1104 => Self::ErrAuthIdInvalid,
            0x1105 => Self::ErrAuthIdExpired,
            0x1201 => Self::ErrSessionUnavailable,
            0x1202 => Self::ErrSessionOpenRejected,
            0x1203 => Self::ErrCompressionVersionMismatch,
            0x1204 => Self::ErrSessionPaused,
            0x1205 => Self::ErrSessionActive,
            0x1301 => Self::ErrIoOutOfRange,
            0x1302 => Self::ErrIoTooLarge,
            0x1303 => Self::ErrIoReadOnly,
            0x1304 => Self::ErrIoFailed,
            code => Self::Unknown(code),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ProtocolHeader {
    pub protocol_version: u8,
    pub header_len: u8,
    pub op_code: ClientOperationCode,
    pub flags: u8,
    pub status_code: ProtocolStatusCode,
    pub reserved: u16,
    pub request_id: u64,
    pub session_id: u64,
}

impl ProtocolHeader {
    pub fn new_request(
        op_code: ClientOperationCode,
        request_id: u64,
        session_id: u64,
    ) -> Result<Self, ProtocolClientError> {
        if request_id == 0 {
            return Err(ProtocolClientError::InvalidRequestId(0));
        }

        Ok(Self {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_LEN,
            op_code,
            flags: 0,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id,
            session_id,
        })
    }

    pub fn encode(self, body: &[u8]) -> Vec<u8> {
        let mut payload = vec![0u8; HEADER_SIZE + body.len()];
        payload[0] = self.protocol_version;
        payload[1] = self.header_len;
        payload[2] = self.op_code as u8;
        payload[3] = self.flags;
        payload[4..6].copy_from_slice(&self.status_code.code().to_be_bytes());
        payload[6..8].copy_from_slice(&self.reserved.to_be_bytes());
        payload[8..16].copy_from_slice(&self.request_id.to_be_bytes());
        payload[16..24].copy_from_slice(&self.session_id.to_be_bytes());
        payload[HEADER_SIZE..].copy_from_slice(body);
        payload
    }

    pub fn is_response(self) -> bool {
        self.flags == FLAG_RESPONSE
    }

    pub fn is_notice(self) -> bool {
        self.flags == FLAG_NOTICE
    }
}

pub fn parse_header(payload: &[u8]) -> Result<ProtocolHeader, ProtocolClientError> {
    if payload.len() < HEADER_SIZE {
        return Err(ProtocolClientError::PayloadTooSmall {
            actual: payload.len(),
        });
    }

    let protocol_version = payload[0];
    if protocol_version != PROTOCOL_VERSION {
        return Err(ProtocolClientError::InvalidProtocolVersion(
            protocol_version,
        ));
    }

    let header_len = payload[1];
    if header_len != HEADER_LEN {
        return Err(ProtocolClientError::InvalidHeaderLength(header_len));
    }

    let op_code = ClientOperationCode::from_u8(payload[2])?;
    let flags = payload[3];
    let status_code = ProtocolStatusCode::from_u16(u16::from_be_bytes(
        payload[4..6].try_into().expect("slice length fixed"),
    ));
    let reserved = u16::from_be_bytes(payload[6..8].try_into().expect("slice length fixed"));
    let request_id = u64::from_be_bytes(payload[8..16].try_into().expect("slice length fixed"));
    let session_id = u64::from_be_bytes(payload[16..24].try_into().expect("slice length fixed"));

    Ok(ProtocolHeader {
        protocol_version,
        header_len,
        op_code,
        flags,
        status_code,
        reserved,
        request_id,
        session_id,
    })
}

pub fn parse_request_header(payload: &[u8]) -> Result<ProtocolHeader, ProtocolClientError> {
    let header = parse_header(payload)?;
    if header.flags != 0 {
        return Err(ProtocolClientError::UnexpectedFlags {
            expected: 0,
            actual: header.flags,
        });
    }
    if header.status_code != ProtocolStatusCode::Ok {
        return Err(ProtocolClientError::InvalidBody("request_status_code"));
    }
    if header.reserved != 0 {
        return Err(ProtocolClientError::ReservedNonZero(header.reserved));
    }
    if header.request_id == 0 {
        return Err(ProtocolClientError::InvalidRequestId(0));
    }
    Ok(header)
}

pub fn decode_gateway_status(payload: &[u8]) -> Result<ProtocolStatusCode, ProtocolClientError> {
    Ok(parse_header(payload)?.status_code)
}

pub(super) fn decode_success_response<'payload>(
    payload: &'payload [u8],
    expected_op_code: ClientOperationCode,
    expected_request_id: u64,
    expected_session_id: Option<u64>,
) -> Result<(ProtocolHeader, &'payload [u8]), ProtocolClientError> {
    let header = parse_header(payload)?;
    validate_response_header(
        header,
        expected_op_code,
        expected_request_id,
        expected_session_id,
    )?;
    if header.status_code != ProtocolStatusCode::Ok {
        return Err(ProtocolClientError::GatewayStatus(header.status_code));
    }
    Ok((header, &payload[HEADER_SIZE..]))
}

pub(super) fn validate_non_zero_session_id(session_id: u64) -> Result<(), ProtocolClientError> {
    if session_id == 0 {
        return Err(ProtocolClientError::UnexpectedSessionId {
            expected: None,
            actual: 0,
        });
    }
    Ok(())
}

fn validate_response_header(
    header: ProtocolHeader,
    expected_op_code: ClientOperationCode,
    expected_request_id: u64,
    expected_session_id: Option<u64>,
) -> Result<(), ProtocolClientError> {
    if header.flags != FLAG_RESPONSE {
        return Err(ProtocolClientError::UnexpectedFlags {
            expected: FLAG_RESPONSE,
            actual: header.flags,
        });
    }
    if header.reserved != 0 {
        return Err(ProtocolClientError::ReservedNonZero(header.reserved));
    }
    if header.op_code != expected_op_code {
        return Err(ProtocolClientError::UnexpectedOpCode {
            expected: Some(expected_op_code),
            actual: header.op_code as u8,
        });
    }
    if header.request_id != expected_request_id {
        return Err(ProtocolClientError::UnexpectedRequestId {
            expected: expected_request_id,
            actual: header.request_id,
        });
    }
    if let Some(expected_session_id) = expected_session_id {
        if header.session_id != expected_session_id {
            return Err(ProtocolClientError::UnexpectedSessionId {
                expected: Some(expected_session_id),
                actual: header.session_id,
            });
        }
    }
    Ok(())
}
