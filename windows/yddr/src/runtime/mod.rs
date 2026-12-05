mod budget;
mod error;
mod hub;
mod identity;
mod incident;
mod manager;
mod metadata;
mod product;
mod provider;
mod recorder;
mod session;
mod state;
mod transition;

pub use budget::BudgetProbeExpired;
pub use budget::BudgetProbeRegistration;
pub use budget::BudgetProbeState;
pub use budget::BudgetProbeStatus;
pub use budget::BudgetRegistryStatus;
pub use budget::register_budget_probe;
pub use error::DiagnosticFailure;
pub use error::InstallProcessManagerError;
pub use error::SessionControlError;
pub use hub::DiagnosticHub;
pub use hub::diagnostic_hub;
pub use incident::IncidentCoordinatorStatus;
pub use incident::IncidentWorkerState;
pub use incident::SnapshotCapture;
pub use incident::SnapshotPhase;
pub use incident::SnapshotProviderRegistration;
pub use incident::SnapshotRegistrationError;
pub use incident::SnapshotRequestContext;
pub use manager::DiagnosticSessionManager;
pub use manager::install_process_session_manager;
pub use manager::process_session_manager;
pub use product::DiagnosticContext;
pub use product::ProductRecorder;
pub use product::ProductSpan;
pub use product::RecordedIncident;
pub use product::RecordedSnapshot;
pub use product::product_recorder;
pub use provider::DiagnosticProvider;
pub use provider::DiagnosticProviderAvailability;
pub use provider::ProviderError;
pub use provider::ProviderSession;
pub use recorder::EventPriority;
pub use recorder::RecordOutcome;
pub use recorder::RecorderConfig;
pub use recorder::RecorderMetricsSnapshot;
pub use recorder::RecorderRuntimeSnapshot;
pub use session::DiagnosticSessionHandle;
pub use session::DiagnosticSessionInfo;
pub use session::DiagnosticSessionLease;
pub use state::DiagnosticFailureStage;
pub use state::DiagnosticManagerConfig;
pub use state::DiagnosticProviderState;
pub use state::DiagnosticProviderStatus;
pub use state::DiagnosticState;
pub use state::DiagnosticStatus;

pub(crate) use hub::process_hub_arc;
pub(crate) use incident::IncidentActivation;
pub(crate) use incident::IncidentActivationNotice;
pub(crate) use incident::IncidentActivationRegistration;
pub(crate) use incident::IncidentCoordinator;
pub(crate) use incident::IncidentTrigger;
pub(crate) use metadata::current_monotonic_ticks;
pub(crate) use recorder::CollectorFinalization;
pub(crate) use recorder::CollectorHandle;
pub(crate) use recorder::CollectorStopError;
pub(crate) use recorder::SessionRecorder;
pub(crate) use recorder::create_recorder;
pub(crate) use recorder::spawn_collector;
pub(crate) use session::SessionGate;

/// Called by the low-frequency process sampler. Probes are only run while a
/// diagnostic session is active; when YDDR is off this is a single atomic load.
pub(crate) fn check_budget_probes() {
    if hub::diagnostic_hub().active_generation().is_some() {
        budget::global().check();
    }
}

#[cfg(test)]
mod tests;
