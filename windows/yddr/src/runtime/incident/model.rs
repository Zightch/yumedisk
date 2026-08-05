use std::time::Duration;

use crate::IncidentSeverity;
use crate::ProductSnapshot;

pub(crate) const INCIDENT_WINDOW: Duration = Duration::from_secs(5);
pub(crate) const SNAPSHOT_CALLBACK_BUDGET: Duration = Duration::from_millis(10);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SnapshotPhase {
    IncidentStart,
    IncidentFinal,
    SessionFinal,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SnapshotRequestContext {
    pub generation: u64,
    pub incident_id: u64,
    pub phase: SnapshotPhase,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum SnapshotCapture {
    Captured(ProductSnapshot),
    Unavailable { code: i64 },
    Failed { code: i64 },
}

impl SnapshotCapture {
    pub const fn unavailable(code: i64) -> Self {
        Self::Unavailable { code }
    }

    pub const fn failed(code: i64) -> Self {
        Self::Failed { code }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct IncidentTrigger {
    pub kind: u32,
    pub severity: IncidentSeverity,
    pub code: u64,
    pub source_flag: u32,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct IncidentActivation {
    pub generation: u64,
    pub incident_id: u64,
    pub until_ticks: u64,
    pub boundary_flag: u32,
    pub started: bool,
}

impl IncidentActivation {
    pub(crate) const fn disabled() -> Self {
        Self {
            generation: 0,
            incident_id: 0,
            until_ticks: 0,
            boundary_flag: 0,
            started: false,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct IncidentActivationNotice {
    pub generation: u64,
    pub incident_id: u64,
    pub until_ticks: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum IncidentCloseReason {
    WindowElapsed = 1,
    Replaced = 2,
    SessionStopped = 3,
}

#[derive(Debug)]
pub(crate) struct IncidentFinalization {
    pub generation: u64,
    pub incident_id: u64,
    pub kind: u32,
    pub severity: IncidentSeverity,
    pub started_ticks: u64,
    pub ended_ticks: u64,
    pub trigger_count: u32,
    pub trigger_flags: u32,
    pub close_reason: IncidentCloseReason,
    pub product_events: u64,
    pub winapi_events: u64,
    pub process_events: u64,
    pub snapshot_requested: u32,
    pub snapshot_captured: u32,
    pub snapshot_unavailable: u32,
    pub snapshot_failed: u32,
    pub snapshot_dropped: u32,
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub(crate) struct CaptureCounts {
    pub requested: u32,
    pub captured: u32,
    pub unavailable: u32,
    pub failed: u32,
    pub dropped: u32,
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct IncidentCoordinatorStatus {
    pub generation: u64,
    pub active_incident_id: u64,
    pub active_until_ticks: u64,
    pub incidents_started: u64,
    pub incident_triggers_joined: u64,
    pub snapshots_requested: u64,
    pub snapshots_captured: u64,
    pub snapshots_unavailable: u64,
    pub snapshots_failed: u64,
    pub snapshots_dropped: u64,
    pub summaries_written: u64,
    pub registered_snapshot_providers: u32,
    pub worker_state: IncidentWorkerState,
    pub activation_notifications_dropped: u64,
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub enum IncidentWorkerState {
    #[default]
    Stopped,
    Starting,
    Running,
    Stopping,
    Failed,
    Shutdown,
}
