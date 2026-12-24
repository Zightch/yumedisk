use std::error::Error;
use std::fmt::{self, Display, Formatter};
use std::time::Duration;

use crate::AtIoError;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum CacheError {
    InvalidConfig(&'static str),
    InvalidRange {
        offset: u64,
        length: usize,
    },
    BackendIo {
        operation: &'static str,
        source: AtIoError,
    },
    TimedOut {
        operation: &'static str,
        timeout: Duration,
    },
    Stopped,
    Internal(CacheFault),
}

/// 仅供诊断区分不变量错误，不要求业务调用方逐项处理。
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum CacheFault {
    WorkerStart(String),
    BufferTooSmall {
        context: &'static str,
        expected: usize,
        actual: usize,
    },
    ArithmeticOverflow(&'static str),
    InvalidBlockDataLength {
        expected: usize,
        actual: usize,
    },
    InvalidValidLength {
        valid_len: usize,
        block_size: usize,
    },
    ResidentBlockAlreadyExists {
        block_index: u64,
    },
    InvariantViolation(&'static str),
}

impl From<CacheFault> for CacheError {
    fn from(fault: CacheFault) -> Self {
        Self::Internal(fault)
    }
}

impl Display for CacheFault {
    fn fmt(&self, f: &mut Formatter<'_>) -> fmt::Result {
        match self {
            Self::WorkerStart(detail) => write!(f, "cache worker startup failed: {detail}"),
            Self::BufferTooSmall {
                context,
                expected,
                actual,
            } => write!(
                f,
                "buffer too small for {context}: expected at least {expected} bytes, got {actual}"
            ),
            Self::ArithmeticOverflow(context) => {
                write!(f, "arithmetic overflow while computing {context}")
            }
            Self::InvalidBlockDataLength { expected, actual } => write!(
                f,
                "invalid resident block data length: expected {expected} bytes, got {actual}"
            ),
            Self::InvalidValidLength {
                valid_len,
                block_size,
            } => write!(
                f,
                "invalid resident valid length: valid_len={valid_len}, block_size={block_size}"
            ),
            Self::ResidentBlockAlreadyExists { block_index } => {
                write!(
                    f,
                    "resident block already exists: block_index={block_index}"
                )
            }
            Self::InvariantViolation(reason) => write!(f, "cache invariant violation: {reason}"),
        }
    }
}

impl Display for CacheError {
    fn fmt(&self, f: &mut Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidConfig(reason) => write!(f, "invalid cache config: {reason}"),
            Self::InvalidRange { offset, length } => {
                write!(f, "invalid request range: offset={offset}, length={length}")
            }
            Self::TimedOut { operation, timeout } => {
                write!(f, "{operation} timed out after {timeout:?}")
            }
            Self::BackendIo { operation, source } => {
                write!(f, "backend {operation} failed: {source}")
            }
            Self::Stopped => write!(f, "cache stopped"),
            Self::Internal(fault) => fault.fmt(f),
        }
    }
}

impl Error for CacheError {
    fn source(&self) -> Option<&(dyn Error + 'static)> {
        match self {
            Self::BackendIo { source, .. } => Some(source),
            _ => None,
        }
    }
}
