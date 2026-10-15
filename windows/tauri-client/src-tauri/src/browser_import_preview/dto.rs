//! Protocol route, action and error value types.

use serde::Deserialize;
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ProtocolAction {
    ImportNetworkDisk,
    StartDiagnostics,
    StopDiagnostics,
    RetryInvalidNetworkDisks,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) struct ProtocolRoute {
    pub(super) entry_url: String,
}

#[derive(Debug, Clone, PartialEq, Eq, Deserialize)]
pub(super) struct EntryPreviewResponse {
    pub(super) display_name: String,
    pub(super) server_url: String,
    pub(super) claim_code: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProtocolError {
    pub(super) reason: &'static str,
    pub(super) status_code: Option<u16>,
    pub(super) entry_url: Option<String>,
}

impl ProtocolError {
    pub(super) fn new(
        reason: &'static str,
        status_code: Option<u16>,
        entry_url: Option<String>,
    ) -> Self {
        Self {
            reason,
            status_code,
            entry_url,
        }
    }

    pub fn reason(&self) -> &'static str {
        self.reason
    }

    pub fn status_code(&self) -> Option<u16> {
        self.status_code
    }

    pub fn entry_url(&self) -> Option<&str> {
        self.entry_url.as_deref()
    }
}
