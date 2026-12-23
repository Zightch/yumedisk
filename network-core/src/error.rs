use std::fmt;

/// Stable client error categories. Hosts map these variants without parsing text.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum NetworkClientError {
    InvalidArgument(&'static str),
    InvalidState(&'static str),
    UnauthorizedDisk { disk_id: String },
    OpenRejected,
    InvalidIo(&'static str),
    IoFailed,
    SessionUnavailable,
    Protocol(String),
    Transport(String),
    Crypto(String),
    CompressionVersionMismatch,
}

impl NetworkClientError {
    /// Numeric category used by the read-only diagnostic snapshot. The values
    /// keep the product mapping's existing stable codes.
    pub const fn diagnostic_kind(&self) -> u16 {
        match self {
            Self::InvalidArgument(_) => 1,
            Self::InvalidState(_) => 2,
            Self::UnauthorizedDisk { .. } => 3,
            Self::OpenRejected => 4,
            Self::InvalidIo(_) => 5,
            Self::IoFailed => 6,
            Self::SessionUnavailable => 7,
            Self::Protocol(_) => 11,
            Self::Transport(_) => 12,
            Self::Crypto(_) => 13,
            Self::CompressionVersionMismatch => 15,
        }
    }

    pub(crate) fn is_retryable_recovery(&self) -> bool {
        matches!(
            self,
            Self::Transport(_)
                | Self::SessionUnavailable
                | Self::UnauthorizedDisk { .. }
                | Self::OpenRejected
                | Self::IoFailed
        )
    }

    pub(crate) fn is_fatal_connection_failure(&self) -> bool {
        matches!(self, Self::Protocol(_) | Self::Crypto(_))
    }
}

pub(crate) const CONTROL_TIMEOUT_DETAIL: &str = "control response timed out";

pub(crate) fn control_timeout_error() -> NetworkClientError {
    NetworkClientError::Protocol(CONTROL_TIMEOUT_DETAIL.to_owned())
}

pub(crate) fn is_control_timeout_error(error: &NetworkClientError) -> bool {
    matches!(error, NetworkClientError::Protocol(detail) if detail == CONTROL_TIMEOUT_DETAIL)
}

impl fmt::Display for NetworkClientError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidArgument(detail) => write!(f, "invalid argument: {detail}"),
            Self::InvalidState(detail) => write!(f, "invalid state: {detail}"),
            Self::UnauthorizedDisk { disk_id } => {
                write!(f, "disk authorization failed: {disk_id}")
            }
            Self::OpenRejected => write!(f, "session open rejected"),
            Self::InvalidIo(detail) => write!(f, "invalid I/O: {detail}"),
            Self::IoFailed => write!(f, "remote I/O failed"),
            Self::SessionUnavailable => write!(f, "session unavailable"),
            Self::Protocol(detail) => write!(f, "protocol error: {detail}"),
            Self::Transport(detail) => write!(f, "transport error: {detail}"),
            Self::Crypto(detail) => write!(f, "crypto error: {detail}"),
            Self::CompressionVersionMismatch => write!(f, "compact version mismatch"),
        }
    }
}

impl std::error::Error for NetworkClientError {}
