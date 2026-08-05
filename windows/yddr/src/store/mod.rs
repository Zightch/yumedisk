mod config;
mod manifest;
mod session;
mod summary;
mod winapi_coverage;

pub use config::SessionStoreLimits;
pub use manifest::ClockCalibration;
pub use manifest::ManifestProviderStatus;
pub use manifest::ManifestSessionState;
pub use manifest::RecorderStatistics;
pub use manifest::SessionManifest;
pub use manifest::SessionStatistics;
pub use session::SessionConfig;
pub use session::SessionFinalization;
pub use session::SessionReadback;
pub use session::SessionStore;
pub use session::StoreError;
pub use session::StoreWriteMode;
pub use session::StoreWriteOutcome;
pub use session::generate_session_summary;
pub use session::read_session;
pub use winapi_coverage::WinApiCoverageEntry;
pub use winapi_coverage::WinApiCoverageReport;
pub use winapi_coverage::WinApiCoverageReportError;
pub use winapi_coverage::generate_winapi_coverage_report;

pub(crate) use summary::render_summary;

#[cfg(test)]
mod tests;
