mod config;
mod manifest;
mod session;
mod stack_report;
mod summary;
mod winapi_coverage;
mod window;

pub use config::SessionStoreLimits;
pub use manifest::ClockCalibration;
pub use manifest::ManifestProviderStatus;
pub use manifest::ManifestSessionState;
pub use manifest::RecorderStatistics;
pub use manifest::SessionManifest;
pub use manifest::SessionStatistics;
pub(crate) use manifest::SnapshotFile;
pub(crate) use manifest::SnapshotManifest;
pub use session::SessionConfig;
pub use session::SessionFinalization;
pub use session::SessionReadback;
pub use session::SessionStore;
pub use session::StoreError;
pub use session::StoreWriteMode;
pub use session::StoreWriteOutcome;
pub use session::generate_session_summary;
pub use session::read_session;
pub use stack_report::NoSymbolResolver;
pub use stack_report::OfflineSymbolResolver;
pub use stack_report::ResolvedEventStack;
pub use stack_report::ResolvedStackFrame;
pub use stack_report::ResolvedSymbol;
pub use stack_report::StackModuleIdentity;
pub use stack_report::StackModuleInterval;
pub use stack_report::StackReport;
pub use stack_report::StackReportError;
pub use stack_report::StackReportIssue;
pub use stack_report::SymbolRequest;
pub use winapi_coverage::WinApiCoverageEntry;
pub use winapi_coverage::WinApiCoverageReport;
pub use winapi_coverage::WinApiCoverageReportError;
pub use winapi_coverage::generate_winapi_coverage_report;

pub(crate) use summary::render_summary;

#[cfg(test)]
mod tests;
