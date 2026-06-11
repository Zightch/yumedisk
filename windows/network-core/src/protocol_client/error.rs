use std::error::Error;
use std::fmt;

use super::wire::{ClientOperationCode, ProtocolStatusCode};

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ProtocolClientError {
    PayloadTooSmall {
        actual: usize,
    },
    InvalidProtocolVersion(u8),
    InvalidHeaderLength(u8),
    ReservedNonZero(u16),
    UnexpectedFlags {
        expected: u8,
        actual: u8,
    },
    UnexpectedOpCode {
        expected: Option<ClientOperationCode>,
        actual: u8,
    },
    UnexpectedRequestId {
        expected: u64,
        actual: u64,
    },
    UnexpectedSessionId {
        expected: Option<u64>,
        actual: u64,
    },
    InvalidRequestId(u64),
    InvalidDiskId,
    InvalidBody(&'static str),
    GatewayStatus(ProtocolStatusCode),
}

impl fmt::Display for ProtocolClientError {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::PayloadTooSmall { actual } => write!(formatter, "payload-too-small: {}", actual),
            Self::InvalidProtocolVersion(actual) => {
                write!(formatter, "invalid-protocol-version: {}", actual)
            }
            Self::InvalidHeaderLength(actual) => {
                write!(formatter, "invalid-header-length: {}", actual)
            }
            Self::ReservedNonZero(actual) => write!(formatter, "reserved-non-zero: {}", actual),
            Self::UnexpectedFlags { expected, actual } => {
                write!(
                    formatter,
                    "unexpected-flags: expected={}, actual={}",
                    expected, actual
                )
            }
            Self::UnexpectedOpCode { expected, actual } => match expected {
                Some(expected) => write!(
                    formatter,
                    "unexpected-op-code: expected=0x{:02x}, actual=0x{:02x}",
                    *expected as u8, actual
                ),
                None => write!(formatter, "unexpected-op-code: actual=0x{:02x}", actual),
            },
            Self::UnexpectedRequestId { expected, actual } => write!(
                formatter,
                "unexpected-request-id: expected={}, actual={}",
                expected, actual
            ),
            Self::UnexpectedSessionId { expected, actual } => match expected {
                Some(expected) => write!(
                    formatter,
                    "unexpected-session-id: expected={}, actual={}",
                    expected, actual
                ),
                None => write!(formatter, "unexpected-session-id: actual={}", actual),
            },
            Self::InvalidRequestId(actual) => write!(formatter, "invalid-request-id: {}", actual),
            Self::InvalidDiskId => formatter.write_str("invalid-disk-id"),
            Self::InvalidBody(reason) => write!(formatter, "invalid-body: {}", reason),
            Self::GatewayStatus(status) => {
                write!(formatter, "gateway-status: 0x{:04x}", status.code())
            }
        }
    }
}

impl Error for ProtocolClientError {}
