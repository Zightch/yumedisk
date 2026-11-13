mod auth;
mod error;
mod io;
mod session;
mod wire;

#[cfg(test)]
mod tests;

pub use self::auth::{AuthFinishRequest, AuthFinishResponse, AuthStartRequest, AuthStartResponse};
pub use self::error::ProtocolClientError;
pub(crate) use self::io::rewrite_write_request_to_raw;
pub use self::io::{ReadAtRequest, ReadAtResponse, WriteAtRequest};
pub use self::session::{
    CompactRenegotiateRequest, CompactRenegotiateResponse, ConnHeartbeatRequest,
    ConnHeartbeatResponse, SessionCloseNotice, SessionDataChangedNotice, SessionDescribeRequest,
    SessionDescribeResponse, SessionOpenRequest, SessionOpenResponse, SessionPauseRequest,
    SessionPauseResponse, SessionResumeRequest, SessionResumeResponse,
};
#[allow(unused_imports)]
pub use self::wire::{
    AUTH_ALGO_VERSION_V1, AUTH_CHALLENGE_TOKEN_MIN_BYTES, AUTH_FINISH_RESPONSE_BYTES,
    AUTH_PROOF_BYTES, AUTH_SALT_BYTES, BACKEND_ID_BYTES, ClientOperationCode, DISK_ID_BYTES,
    FLAG_NOTICE, FLAG_RESPONSE, HEADER_LEN, HEADER_SIZE, IO_COMPRESS_RAW, IO_COMPRESS_SOLID_BYTE,
    IO_COMPRESS_ZSTD_1, IO_COMPRESS_ZSTD_3, MAX_DATA_PLANE_RAW_BYTES, PROTOCOL_VERSION,
    ProtocolHeader, ProtocolStatusCode, READ_AT_REQUEST_BODY_BYTES, READ_AT_RESPONSE_HEADER_BYTES,
    SESSION_CLOSE_NOTICE_BYTES, SESSION_CLOSE_REASON_CLIENT_CONNECTION_REPLACED,
    SESSION_CLOSE_REASON_GATEWAY_SHUTDOWN, SESSION_CLOSE_REASON_NORMAL_CLOSE,
    SESSION_CLOSE_REASON_PROTOCOL_ERROR, SESSION_CLOSE_REASON_ROUTE_LOST,
    SESSION_CLOSE_REASON_UPSTREAM_SESSION_CLOSED, SESSION_DESCRIBE_RESPONSE_BYTES,
    SESSION_FLAG_READ_ONLY, WRITE_AT_REQUEST_HEADER_BYTES, decode_gateway_status, parse_header,
    parse_request_header,
};
