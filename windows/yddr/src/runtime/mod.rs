mod hub;
mod manager;
mod metadata;
mod provider;
mod recorder;
mod session;
mod transition;

pub use hub::DiagnosticHub;
pub use hub::diagnostic_hub;
pub use manager::DiagnosticFailure;
pub use manager::DiagnosticFailureStage;
pub use manager::DiagnosticManagerConfig;
pub use manager::DiagnosticProviderState;
pub use manager::DiagnosticProviderStatus;
pub use manager::DiagnosticSessionManager;
pub use manager::DiagnosticState;
pub use manager::DiagnosticStatus;
pub use manager::InstallProcessManagerError;
pub use manager::SessionControlError;
pub use manager::install_process_session_manager;
pub use manager::process_session_manager;
pub use provider::DiagnosticProvider;
pub use provider::ProviderError;
pub use provider::ProviderSession;
pub use recorder::EventPriority;
pub use recorder::RecordOutcome;
pub use recorder::RecorderConfig;
pub use recorder::RecorderMetricsSnapshot;
pub use session::DiagnosticSessionHandle;
pub use session::DiagnosticSessionInfo;
pub use session::DiagnosticSessionLease;

pub(crate) use hub::process_hub_arc;
pub(crate) use recorder::CollectorFinalization;
pub(crate) use recorder::CollectorHandle;
pub(crate) use recorder::CollectorStopError;
pub(crate) use recorder::SessionRecorder;
pub(crate) use recorder::create_recorder;
pub(crate) use recorder::spawn_collector;
pub(crate) use session::SessionGate;

#[cfg(test)]
mod tests;
