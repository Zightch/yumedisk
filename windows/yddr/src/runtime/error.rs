use thiserror::Error;

use super::state::DiagnosticFailureStage;

#[derive(Debug, Clone, Error, PartialEq, Eq)]
#[error("YDDR {stage:?} failed: {message}")]
pub struct DiagnosticFailure {
    pub stage: DiagnosticFailureStage,
    pub message: String,
}

impl DiagnosticFailure {
    pub(crate) fn new(stage: DiagnosticFailureStage, message: impl Into<String>) -> Self {
        Self {
            stage,
            message: message.into(),
        }
    }
}

#[derive(Debug, Error)]
pub enum SessionControlError {
    #[error("YDDR process diagnostics are shutting down")]
    ShuttingDown,
    #[error("YDDR lifecycle transition did not become available before its deadline")]
    TransitionTimedOut,
    #[error("the previous YDDR session still requires cleanup")]
    CleanupRequired,
    #[error(transparent)]
    Failed(#[from] DiagnosticFailure),
}

#[derive(Debug, Error)]
pub enum InstallProcessManagerError {
    #[error("invalid YDDR process manager configuration: {0}")]
    InvalidConfiguration(String),
    #[error("the process YDDR session manager is already installed")]
    AlreadyInstalled,
}
