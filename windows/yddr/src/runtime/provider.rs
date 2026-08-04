use std::fmt;
use std::sync::Arc;
use std::time::Instant;

use thiserror::Error;

use super::DiagnosticSessionHandle;
use super::DiagnosticSessionInfo;

#[derive(Clone)]
pub struct ProviderSession {
    info: DiagnosticSessionInfo,
    handle: DiagnosticSessionHandle,
}

impl ProviderSession {
    pub(crate) fn new(info: DiagnosticSessionInfo, handle: DiagnosticSessionHandle) -> Self {
        Self { info, handle }
    }

    pub fn info(&self) -> &DiagnosticSessionInfo {
        &self.info
    }

    pub fn handle(&self) -> DiagnosticSessionHandle {
        self.handle.clone()
    }
}

impl fmt::Debug for ProviderSession {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("ProviderSession")
            .field("info", &self.info)
            .finish_non_exhaustive()
    }
}

pub trait DiagnosticProvider: Send + Sync + 'static {
    fn name(&self) -> &'static str;

    fn start(&self, session: ProviderSession, deadline: Instant) -> Result<(), ProviderError>;

    fn stop(&self, deadline: Instant) -> Result<(), ProviderError>;

    fn shutdown(&self, _deadline: Instant) -> Result<(), ProviderError> {
        Ok(())
    }
}

#[derive(Debug, Clone, Error, PartialEq, Eq)]
#[error("{message}")]
pub struct ProviderError {
    message: Arc<str>,
}

impl ProviderError {
    pub fn new(message: impl Into<String>) -> Self {
        Self {
            message: Arc::from(message.into()),
        }
    }

    pub fn message(&self) -> &str {
        &self.message
    }
}

impl From<&str> for ProviderError {
    fn from(message: &str) -> Self {
        Self::new(message)
    }
}

impl From<String> for ProviderError {
    fn from(message: String) -> Self {
        Self::new(message)
    }
}
