use std::fmt;
use std::sync::Arc;
use std::sync::LazyLock;
use std::sync::RwLock;
use std::sync::TryLockError;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;

use super::DiagnosticSessionLease;
use super::EventPriority;
use super::IncidentCoordinator;
use super::IncidentCoordinatorStatus;
use super::RecordOutcome;
use super::SessionGate;
use super::SnapshotCapture;
use super::SnapshotProviderRegistration;
use super::SnapshotRegistrationError;
use super::SnapshotRequestContext;
use super::session::SessionGateError;
use crate::DictionaryRecord;
use crate::EventRecord;

static PROCESS_HUB: LazyLock<Arc<DiagnosticHub>> = LazyLock::new(|| Arc::new(DiagnosticHub::new()));

pub struct DiagnosticHub {
    active_generation: AtomicU64,
    active: RwLock<Option<Arc<SessionGate>>>,
    incidents: Arc<IncidentCoordinator>,
}

impl DiagnosticHub {
    pub(crate) fn new() -> Self {
        Self {
            active_generation: AtomicU64::new(0),
            active: RwLock::new(None),
            incidents: Arc::new(IncidentCoordinator::new()),
        }
    }

    pub fn register_snapshot_provider<F>(
        &self,
        source_id: u32,
        snapshot_kind: u32,
        callback: F,
    ) -> Result<SnapshotProviderRegistration, SnapshotRegistrationError>
    where
        F: Fn(SnapshotRequestContext) -> SnapshotCapture + Send + Sync + 'static,
    {
        self.incidents
            .register_snapshot_provider(source_id, snapshot_kind, callback)
    }

    pub fn incident_status(&self) -> IncidentCoordinatorStatus {
        self.incidents.status()
    }

    pub(crate) fn incident_coordinator(&self) -> Arc<IncidentCoordinator> {
        Arc::clone(&self.incidents)
    }

    pub fn active_generation(&self) -> Option<u64> {
        match self.active_generation.load(Ordering::Acquire) {
            0 => None,
            generation => Some(generation),
        }
    }

    pub fn try_enter(&self) -> Option<DiagnosticSessionLease> {
        let generation = self.active_generation.load(Ordering::Acquire);
        if generation == 0 {
            return None;
        }
        self.try_enter_generation(generation)
    }

    pub fn try_enter_generation(&self, generation: u64) -> Option<DiagnosticSessionLease> {
        if generation == 0 || self.active_generation.load(Ordering::Acquire) != generation {
            return None;
        }

        let active = match self.active.try_read() {
            Ok(active) => active,
            Err(TryLockError::WouldBlock) => return None,
            Err(TryLockError::Poisoned(error)) => error.into_inner(),
        };
        let session = active.as_ref()?;
        if session.info().generation != generation {
            return None;
        }
        session.try_enter()
    }

    pub fn record_event(&self, priority: EventPriority, event: EventRecord) -> RecordOutcome {
        match self.try_enter() {
            Some(lease) => lease.record_event(priority, event),
            None => RecordOutcome::Disabled,
        }
    }

    pub fn record_event_for_generation(
        &self,
        generation: u64,
        priority: EventPriority,
        event: EventRecord,
    ) -> RecordOutcome {
        match self.try_enter() {
            Some(lease) => lease.record_event_for_generation(generation, priority, event),
            None => RecordOutcome::Disabled,
        }
    }

    pub fn record_dictionary(
        &self,
        priority: EventPriority,
        record: DictionaryRecord,
    ) -> RecordOutcome {
        match self.try_enter() {
            Some(lease) => lease.record_dictionary(priority, record),
            None => RecordOutcome::Disabled,
        }
    }

    pub(crate) fn activate(&self, session: Arc<SessionGate>) -> Result<(), HubTransitionError> {
        let mut active = self
            .active
            .write()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if active.is_some() {
            return Err(HubTransitionError::AlreadyActive);
        }
        session.activate().map_err(HubTransitionError::Session)?;
        let generation = session.info().generation;
        *active = Some(session);
        drop(active);
        self.active_generation.store(generation, Ordering::Release);
        Ok(())
    }

    pub(crate) fn deactivate(
        &self,
        expected_generation: u64,
    ) -> Result<Arc<SessionGate>, HubTransitionError> {
        let mut active = self
            .active
            .write()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        let session = active.as_ref().ok_or(HubTransitionError::NoActiveSession)?;
        if session.info().generation != expected_generation {
            return Err(HubTransitionError::GenerationMismatch {
                expected: expected_generation,
                actual: session.info().generation,
            });
        }

        session.close();
        self.active_generation.store(0, Ordering::Release);
        Ok(active.take().expect("checked active YDDR session"))
    }
}

pub fn diagnostic_hub() -> &'static DiagnosticHub {
    PROCESS_HUB.as_ref()
}

pub(crate) fn process_hub_arc() -> Arc<DiagnosticHub> {
    Arc::clone(&PROCESS_HUB)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum HubTransitionError {
    AlreadyActive,
    NoActiveSession,
    GenerationMismatch { expected: u64, actual: u64 },
    Session(SessionGateError),
}

impl fmt::Display for HubTransitionError {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::AlreadyActive => {
                formatter.write_str("diagnostic hub already has an active session")
            }
            Self::NoActiveSession => {
                formatter.write_str("diagnostic hub has no active session to stop")
            }
            Self::GenerationMismatch { expected, actual } => write!(
                formatter,
                "diagnostic hub generation mismatch: expected={expected}, actual={actual}"
            ),
            Self::Session(_) => {
                formatter.write_str("diagnostic session gate is not in the prepared state")
            }
        }
    }
}
