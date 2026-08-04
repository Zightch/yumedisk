use std::sync::Arc;
use std::sync::LazyLock;
use std::sync::RwLock;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;

use super::DiagnosticSessionLease;
use super::SessionGate;
use super::session::SessionGateError;

static PROCESS_HUB: LazyLock<Arc<DiagnosticHub>> = LazyLock::new(|| Arc::new(DiagnosticHub::new()));

pub struct DiagnosticHub {
    active_generation: AtomicU64,
    active: RwLock<Option<Arc<SessionGate>>>,
}

impl DiagnosticHub {
    pub(crate) fn new() -> Self {
        Self {
            active_generation: AtomicU64::new(0),
            active: RwLock::new(None),
        }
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

        let active = self
            .active
            .read()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        let session = active.as_ref()?;
        if session.info().generation != generation {
            return None;
        }
        session.try_enter()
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
