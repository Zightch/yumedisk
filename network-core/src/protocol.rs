use crate::error::NetworkClientError;
use crate::types::MAX_DATA_PLANE_RAW_BYTES;

pub const PROTOCOL_VERSION: u8 = 5;
pub const HEADER_SIZE: usize = 24;
pub const FLAG_RESPONSE: u8 = 1 << 0;
pub const FLAG_NOTICE: u8 = 1 << 1;
pub const MAX_COMPACT_VERSIONS: usize = 64;

pub const OP_AUTH_START: u8 = 0x01;
pub const OP_AUTH_FINISH: u8 = 0x02;
pub const OP_SESSION_OPEN: u8 = 0x03;
pub const OP_SESSION_DESCRIBE: u8 = 0x04;
pub const OP_SESSION_CLOSE_NOTICE: u8 = 0x05;
pub const OP_SESSION_DATA_CHANGED_NOTICE: u8 = 0x06;
pub const OP_SESSION_PAUSE: u8 = 0x07;
pub const OP_SESSION_RESUME: u8 = 0x08;
pub const OP_COMPACT_RENEGOTIATE: u8 = 0x09;
pub const OP_READ_AT: u8 = 0x10;
pub const OP_WRITE_AT: u8 = 0x11;
pub const OP_CONN_HEARTBEAT: u8 = 0x12;

pub const STATUS_OK: u16 = 0x0000;
pub const STATUS_PROTOCOL_VERSION: u16 = 0x1001;
pub const STATUS_BAD_HEADER: u16 = 0x1002;
pub const STATUS_BAD_BODY: u16 = 0x1003;
pub const STATUS_INVALID_REQUEST: u16 = 0x1004;
pub const STATUS_UNSUPPORTED_OP: u16 = 0x1005;
pub const STATUS_AUTH_FAILED: u16 = 0x1101;
pub const STATUS_AUTH_EXPIRED: u16 = 0x1102;
pub const STATUS_AUTH_CHALLENGE_INVALID: u16 = 0x1103;
pub const STATUS_AUTH_ID_INVALID: u16 = 0x1104;
pub const STATUS_AUTH_ID_EXPIRED: u16 = 0x1105;
pub const STATUS_SESSION_UNAVAILABLE: u16 = 0x1201;
pub const STATUS_SESSION_OPEN_REJECTED: u16 = 0x1202;
pub const STATUS_COMPRESSION_VERSION_MISMATCH: u16 = 0x1203;
pub const STATUS_SESSION_PAUSED: u16 = 0x1204;
pub const STATUS_SESSION_ACTIVE: u16 = 0x1205;
pub const STATUS_IO_OUT_OF_RANGE: u16 = 0x1301;
pub const STATUS_IO_LARGE: u16 = 0x1302;
pub const STATUS_IO_READ_ONLY: u16 = 0x1303;
pub const STATUS_IO_FAILED: u16 = 0x1304;

pub const REASON_ROUTE_LOST: u16 = 1;
pub const REASON_GATEWAY_SHUTDOWN: u16 = 2;
pub const REASON_UPSTREAM_SESSION_CLOSED: u16 = 3;
pub const REASON_CLIENT_CONNECTION_REPLACED: u16 = 4;
pub const REASON_NORMAL_CLOSE: u16 = 5;
pub const REASON_PROTOCOL_ERROR: u16 = 6;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct ProtocolHeader {
    pub protocol_version: u8,
    pub header_len: u8,
    pub op_code: u8,
    pub flags: u8,
    pub status_code: u16,
    pub reserved: u16,
    pub request_id: u64,
    pub session_id: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum HeaderKind {
    Request,
    Response,
    Notice,
}

fn protocol_error(detail: &'static str) -> NetworkClientError {
    NetworkClientError::Protocol(detail.to_owned())
}

pub fn parse_header(payload: &[u8]) -> Result<ProtocolHeader, NetworkClientError> {
    if payload.len() < HEADER_SIZE {
        return Err(protocol_error("payload smaller than header"));
    }
    let header = ProtocolHeader {
        protocol_version: payload[0],
        header_len: payload[1],
        op_code: payload[2],
        flags: payload[3],
        status_code: u16::from_be_bytes([payload[4], payload[5]]),
        reserved: u16::from_be_bytes([payload[6], payload[7]]),
        request_id: u64::from_be_bytes(payload[8..16].try_into().expect("header request id")),
        session_id: u64::from_be_bytes(payload[16..24].try_into().expect("header session id")),
    };
    validate_common_header(header)?;
    Ok(header)
}

pub fn validate_common_header(header: ProtocolHeader) -> Result<(), NetworkClientError> {
    if header.protocol_version != PROTOCOL_VERSION {
        return Err(protocol_error("unsupported protocol version"));
    }
    if header.header_len as usize != HEADER_SIZE {
        return Err(protocol_error("unsupported header length"));
    }
    if header.reserved != 0 {
        return Err(protocol_error("reserved header field must be zero"));
    }
    if header.flags & !(FLAG_RESPONSE | FLAG_NOTICE) != 0 {
        return Err(protocol_error("unknown header flags"));
    }
    Ok(())
}

#[cfg(any(test, feature = "test-support", feature = "probe"))]
pub fn classify_header(header: ProtocolHeader) -> Result<HeaderKind, NetworkClientError> {
    validate_common_header(header)?;
    classify_flags(header)
}

pub(crate) fn parse_message(
    payload: &[u8],
) -> Result<(ProtocolHeader, HeaderKind, &[u8]), NetworkClientError> {
    let header = parse_header(payload)?;
    Ok((header, classify_flags(header)?, &payload[HEADER_SIZE..]))
}

fn classify_flags(header: ProtocolHeader) -> Result<HeaderKind, NetworkClientError> {
    if header.flags == 0 {
        if header.status_code != 0 {
            return Err(protocol_error("request status must be zero"));
        }
        if header.request_id == 0 {
            return Err(protocol_error("request id must be non-zero"));
        }
        Ok(HeaderKind::Request)
    } else if header.flags == FLAG_RESPONSE {
        if header.request_id == 0 {
            return Err(protocol_error("response request id must be non-zero"));
        }
        Ok(HeaderKind::Response)
    } else if header.flags == FLAG_NOTICE {
        if header.request_id != 0 {
            return Err(protocol_error("notice request id must be zero"));
        }
        if header.status_code != 0 {
            return Err(protocol_error("notice status must be zero"));
        }
        if header.session_id == 0 {
            return Err(protocol_error(
                "session notice requires a non-zero session id",
            ));
        }
        Ok(HeaderKind::Notice)
    } else {
        Err(protocol_error("mixed response and notice flags"))
    }
}

fn encode_header(header: ProtocolHeader, body: &[u8]) -> Vec<u8> {
    let mut payload = Vec::with_capacity(HEADER_SIZE + body.len());
    payload.extend_from_slice(&[
        header.protocol_version,
        header.header_len,
        header.op_code,
        header.flags,
    ]);
    payload.extend_from_slice(&header.status_code.to_be_bytes());
    payload.extend_from_slice(&header.reserved.to_be_bytes());
    payload.extend_from_slice(&header.request_id.to_be_bytes());
    payload.extend_from_slice(&header.session_id.to_be_bytes());
    payload.extend_from_slice(body);
    payload
}

pub fn build_request(op_code: u8, session_id: u64, request_id: u64, body: &[u8]) -> Vec<u8> {
    encode_header(
        ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code,
            flags: 0,
            status_code: 0,
            reserved: 0,
            request_id,
            session_id,
        },
        body,
    )
}

#[cfg(any(feature = "test-support", feature = "probe"))]
pub fn build_response(
    op_code: u8,
    request_id: u64,
    session_id: u64,
    status_code: u16,
    body: &[u8],
) -> Vec<u8> {
    encode_header(
        ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code,
            flags: FLAG_RESPONSE,
            status_code,
            reserved: 0,
            request_id,
            session_id,
        },
        body,
    )
}

pub fn build_notice(op_code: u8, session_id: u64, body: &[u8]) -> Vec<u8> {
    encode_header(
        ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code,
            flags: FLAG_NOTICE,
            status_code: 0,
            reserved: 0,
            request_id: 0,
            session_id,
        },
        body,
    )
}

pub fn validate_versions(versions: &[u16]) -> Result<(), NetworkClientError> {
    if versions.is_empty() || versions.len() > MAX_COMPACT_VERSIONS {
        return Err(protocol_error("compact version count out of range"));
    }
    if versions[0] != 0 || !versions.windows(2).all(|pair| pair[0] < pair[1]) {
        return Err(protocol_error(
            "compact versions must be sorted, unique and contain 0",
        ));
    }
    Ok(())
}

pub fn build_compact_versions_body(versions: &[u16]) -> Result<Vec<u8>, NetworkClientError> {
    validate_versions(versions)?;
    let mut body = Vec::with_capacity(1 + versions.len() * 2);
    body.push(versions.len() as u8);
    for version in versions {
        body.extend_from_slice(&version.to_be_bytes());
    }
    Ok(body)
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CompactRenegotiateResponse {
    pub selected_version: u16,
    pub server_versions: Vec<u16>,
    pub warning: u8,
}

// The offer owns the bytes sent on the wire and borrows the exact version
// set they represent. A profile update cannot change the response check.
pub(crate) struct CompactOffer<'a> {
    pub(crate) body: Vec<u8>,
    advertised: &'a [u16],
}

impl<'a> CompactOffer<'a> {
    pub(crate) fn new(advertised: &'a [u16]) -> Result<Self, NetworkClientError> {
        Ok(Self {
            body: build_compact_versions_body(advertised)?,
            advertised,
        })
    }

    pub(crate) fn parse_response(
        &self,
        body: &[u8],
    ) -> Result<CompactRenegotiateResponse, NetworkClientError> {
        parse_selection(body, self.advertised)
    }
}

#[cfg(any(test, feature = "probe", feature = "test-support"))]
pub fn parse_compact_renegotiate_response(
    body: &[u8],
    advertised: &[u16],
) -> Result<CompactRenegotiateResponse, NetworkClientError> {
    validate_versions(advertised)?;
    parse_selection(body, advertised)
}

fn parse_selection(
    body: &[u8],
    advertised: &[u16],
) -> Result<CompactRenegotiateResponse, NetworkClientError> {
    if body.len() < 4 {
        return Err(protocol_error("compact renegotiate response too short"));
    }
    let selected = u16::from_be_bytes([body[0], body[1]]);
    let count = body[2] as usize;
    let warning = body[3];
    if count == 0 || count > MAX_COMPACT_VERSIONS || warning > 1 {
        return Err(protocol_error(
            "compact renegotiate response header invalid",
        ));
    }
    if body.len() != 4 + count * 2 {
        return Err(protocol_error(
            "compact renegotiate response length invalid",
        ));
    }
    let mut versions = Vec::with_capacity(count);
    for index in 0..count {
        let start = 4 + index * 2;
        versions.push(u16::from_be_bytes([body[start], body[start + 1]]));
    }
    validate_versions(&versions)?;
    if selected != 0 && !versions.contains(&selected) {
        return Err(protocol_error("selected compact version not in server set"));
    }
    // The request builder and the parser both require sorted sets starting at zero.
    let common = versions
        .iter()
        .rev()
        .copied()
        .find(|v| advertised.binary_search(v).is_ok());
    if common != Some(selected) {
        return Err(NetworkClientError::CompressionVersionMismatch);
    }
    let no_common = selected == 0 && versions.len() > 1 && advertised.len() > 1;
    if warning != u8::from(no_common) {
        return Err(protocol_error(
            "compact warning inconsistent with version sets",
        ));
    }
    Ok(CompactRenegotiateResponse {
        selected_version: selected,
        server_versions: versions,
        warning,
    })
}

pub fn build_auth_start_body(disk_id: [u8; 16]) -> Vec<u8> {
    disk_id.to_vec()
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AuthStartResponse {
    pub algo_version: u8,
    pub ttl_seconds: u16,
    pub salt: [u8; 16],
    pub challenge_token: Vec<u8>,
}

pub fn parse_auth_start_response(body: &[u8]) -> Result<AuthStartResponse, NetworkClientError> {
    if body.len() < 21 {
        return Err(protocol_error("auth start response too short"));
    }
    let token_len = u16::from_be_bytes([body[19], body[20]]) as usize;
    if token_len == 0 || body.len() != 21 + token_len {
        return Err(protocol_error("auth start challenge token length invalid"));
    }
    let ttl_seconds = u16::from_be_bytes([body[1], body[2]]);
    if body[0] != 1 || ttl_seconds == 0 {
        return Err(protocol_error("unsupported auth algorithm or TTL"));
    }
    let mut salt = [0u8; 16];
    salt.copy_from_slice(&body[3..19]);
    Ok(AuthStartResponse {
        algo_version: body[0],
        ttl_seconds,
        salt,
        challenge_token: body[21..].to_vec(),
    })
}

pub fn build_auth_finish_body(
    challenge_token: &[u8],
    proof: &[u8; 64],
) -> Result<Vec<u8>, NetworkClientError> {
    if challenge_token.is_empty() || challenge_token.len() > u16::MAX as usize {
        return Err(protocol_error("auth challenge token length invalid"));
    }
    let mut body = Vec::with_capacity(2 + challenge_token.len() + 64);
    body.extend_from_slice(&(challenge_token.len() as u16).to_be_bytes());
    body.extend_from_slice(challenge_token);
    body.extend_from_slice(proof);
    Ok(body)
}

pub fn parse_auth_finish_response(body: &[u8]) -> Result<u64, NetworkClientError> {
    if body.len() != 8 {
        return Err(protocol_error("auth finish response length invalid"));
    }
    let auth_id = u64::from_be_bytes(body.try_into().expect("auth id bytes"));
    if auth_id == 0 {
        return Err(protocol_error("auth id must be non-zero"));
    }
    Ok(auth_id)
}

pub fn build_session_open_body(auth_id: u64) -> Result<Vec<u8>, NetworkClientError> {
    if auth_id == 0 {
        return Err(protocol_error("auth id must be non-zero"));
    }
    Ok(auth_id.to_be_bytes().to_vec())
}

pub fn parse_session_describe_response(
    body: &[u8],
) -> Result<crate::types::SessionMetadata, NetworkClientError> {
    if body.len() != 28 {
        return Err(protocol_error("session describe response length invalid"));
    }
    let flags = u16::from_be_bytes([body[8], body[9]]);
    let reserved = u16::from_be_bytes([body[10], body[11]]);
    if reserved != 0 || flags & !1 != 0 {
        return Err(protocol_error("session describe flags or reserved invalid"));
    }
    let disk_size_bytes = u64::from_be_bytes(body[0..8].try_into().expect("disk size bytes"));
    if disk_size_bytes == 0 {
        return Err(protocol_error("session disk size must be non-zero"));
    }
    let mut backend_id = [0u8; 16];
    backend_id.copy_from_slice(&body[12..28]);
    Ok(crate::types::SessionMetadata {
        disk_size_bytes,
        read_only: flags & 1 != 0,
        backend_id,
    })
}

pub fn build_read_body(offset: u64, length: usize) -> Result<Vec<u8>, NetworkClientError> {
    if length == 0 || length > MAX_DATA_PLANE_RAW_BYTES {
        return Err(NetworkClientError::InvalidArgument("read_length"));
    }
    let mut body = Vec::with_capacity(12);
    body.extend_from_slice(&offset.to_be_bytes());
    body.extend_from_slice(&(length as u32).to_be_bytes());
    Ok(body)
}

pub fn build_write_body(
    offset: u64,
    length: usize,
    compress: u8,
    payload: &[u8],
) -> Result<Vec<u8>, NetworkClientError> {
    if length == 0 || length > MAX_DATA_PLANE_RAW_BYTES {
        return Err(NetworkClientError::InvalidArgument("write_length"));
    }
    if payload.is_empty() || payload.len() > MAX_DATA_PLANE_RAW_BYTES {
        return Err(NetworkClientError::Protocol(
            "write payload length out of range".to_owned(),
        ));
    }
    if (compress == 0 && payload.len() != length) || (compress == 255 && payload.len() != 1) {
        return Err(NetworkClientError::Protocol(
            "write payload shape does not match compress code".to_owned(),
        ));
    }
    let mut body = Vec::with_capacity(13 + payload.len());
    body.extend_from_slice(&offset.to_be_bytes());
    body.extend_from_slice(&(length as u32).to_be_bytes());
    body.push(compress);
    body.extend_from_slice(payload);
    Ok(body)
}

pub fn parse_session_close_notice_body(body: &[u8]) -> Result<u16, NetworkClientError> {
    if body.len() != 2 {
        return Err(protocol_error("session close notice body length invalid"));
    }
    Ok(u16::from_be_bytes([body[0], body[1]]))
}

pub fn build_session_close_notice_body(reason_code: u16) -> Vec<u8> {
    reason_code.to_be_bytes().to_vec()
}

pub fn status_error(status: u16, context: &'static str) -> NetworkClientError {
    match status {
        STATUS_PROTOCOL_VERSION => {
            NetworkClientError::Protocol(format!("{context}: protocol version mismatch"))
        }
        STATUS_BAD_HEADER => NetworkClientError::Protocol(format!("{context}: bad header")),
        STATUS_BAD_BODY => NetworkClientError::Protocol(format!("{context}: bad body")),
        STATUS_INVALID_REQUEST => {
            NetworkClientError::Protocol(format!("{context}: invalid request"))
        }
        STATUS_UNSUPPORTED_OP => NetworkClientError::Protocol(format!("{context}: unsupported op")),
        STATUS_AUTH_FAILED => NetworkClientError::Protocol(format!("{context}: auth failed")),
        STATUS_AUTH_EXPIRED => NetworkClientError::Protocol(format!("{context}: auth expired")),
        STATUS_AUTH_CHALLENGE_INVALID => {
            NetworkClientError::Protocol(format!("{context}: auth challenge invalid"))
        }
        STATUS_AUTH_ID_INVALID => {
            NetworkClientError::Protocol(format!("{context}: auth id invalid"))
        }
        STATUS_AUTH_ID_EXPIRED => {
            NetworkClientError::Protocol(format!("{context}: auth id expired"))
        }
        STATUS_SESSION_UNAVAILABLE => NetworkClientError::SessionUnavailable,
        STATUS_SESSION_OPEN_REJECTED => NetworkClientError::OpenRejected,
        STATUS_COMPRESSION_VERSION_MISMATCH => NetworkClientError::CompressionVersionMismatch,
        STATUS_SESSION_PAUSED => NetworkClientError::Protocol(format!("{context}: session paused")),
        STATUS_SESSION_ACTIVE => NetworkClientError::Protocol(format!("{context}: session active")),
        STATUS_IO_OUT_OF_RANGE => NetworkClientError::InvalidIo("out_of_range"),
        STATUS_IO_LARGE => NetworkClientError::InvalidIo("too_large"),
        STATUS_IO_READ_ONLY => NetworkClientError::InvalidIo("read_only"),
        STATUS_IO_FAILED => NetworkClientError::IoFailed,
        other => NetworkClientError::Protocol(format!("{context}: status 0x{other:04x}")),
    }
}

pub(crate) fn status_error_is_business(status: u16) -> bool {
    matches!(
        status,
        STATUS_SESSION_UNAVAILABLE
            | STATUS_IO_OUT_OF_RANGE
            | STATUS_IO_LARGE
            | STATUS_IO_READ_ONLY
            | STATUS_IO_FAILED
    )
}

pub fn map_auth_status(status: u16, disk_id: &str, context: &'static str) -> NetworkClientError {
    match status {
        STATUS_AUTH_FAILED => NetworkClientError::UnauthorizedDisk {
            disk_id: disk_id.to_owned(),
        },
        STATUS_INVALID_REQUEST => NetworkClientError::InvalidState(context),
        other => status_error(other, context),
    }
}

#[cfg(test)]
mod tests;
