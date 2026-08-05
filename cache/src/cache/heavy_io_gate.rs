use std::sync::TryLockError;
use std::sync::{Condvar, Mutex};
#[cfg(any(test, feature = "test-hooks"))]
use std::time::Instant;

#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{HeavyIoRecorder, HeavyIoStage};

pub(crate) const DEFAULT_GLOBAL_HEAVY_IO_PARALLELISM: usize = 4;
pub(crate) const DEFAULT_TEMP_LOCAL_HEAVY_IO_PARALLELISM: usize = 4;
pub(crate) const DEFAULT_RIGHT_HEAVY_IO_PARALLELISM: usize = 4;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum HeavyIoBudgetClass {
    TempLocal,
    Right,
}

#[derive(Debug)]
pub(super) struct HeavyIoGate {
    limits: HeavyIoGateLimits,
    state: Mutex<HeavyIoGateState>,
    changed: Condvar,
}

#[derive(Debug, Clone, Copy)]
struct HeavyIoGateLimits {
    global_parallelism: usize,
    temp_local_parallelism: usize,
    right_parallelism: usize,
}

#[derive(Debug, Default)]
struct HeavyIoGateState {
    global_in_flight: usize,
    temp_local_in_flight: usize,
    right_in_flight: usize,
}

#[derive(Debug, Clone, Copy)]
pub(super) struct HeavyIoDiagnosticSnapshot {
    pub global_in_flight: u64,
    pub temp_local_in_flight: u64,
    pub right_in_flight: u64,
}

#[derive(Debug)]
struct HeavyIoPermit<'a> {
    gate: &'a HeavyIoGate,
    class: HeavyIoBudgetClass,
}

impl HeavyIoGate {
    pub(super) fn new() -> Self {
        Self {
            limits: HeavyIoGateLimits {
                global_parallelism: DEFAULT_GLOBAL_HEAVY_IO_PARALLELISM,
                temp_local_parallelism: DEFAULT_TEMP_LOCAL_HEAVY_IO_PARALLELISM,
                right_parallelism: DEFAULT_RIGHT_HEAVY_IO_PARALLELISM,
            },
            state: Mutex::new(HeavyIoGateState::default()),
            changed: Condvar::new(),
        }
    }

    pub(super) fn run<T, F>(
        &self,
        class: HeavyIoBudgetClass,
        #[cfg(any(test, feature = "test-hooks"))] stage: HeavyIoStage,
        #[cfg(any(test, feature = "test-hooks"))] recorder: &HeavyIoRecorder,
        op: F,
    ) -> T
    where
        F: FnOnce() -> T,
    {
        let _permit = self.acquire(
            class,
            #[cfg(any(test, feature = "test-hooks"))]
            stage,
            #[cfg(any(test, feature = "test-hooks"))]
            recorder,
        );
        op()
    }

    fn acquire(
        &self,
        class: HeavyIoBudgetClass,
        #[cfg(any(test, feature = "test-hooks"))] stage: HeavyIoStage,
        #[cfg(any(test, feature = "test-hooks"))] recorder: &HeavyIoRecorder,
    ) -> HeavyIoPermit<'_> {
        #[cfg(any(test, feature = "test-hooks"))]
        let wait_started_at = Instant::now();
        #[cfg(any(test, feature = "test-hooks"))]
        let mut waited_for_global = false;
        #[cfg(any(test, feature = "test-hooks"))]
        let mut waited_for_class = false;
        let mut state = self.state.lock().unwrap();
        while !self.can_acquire(class, &state) {
            #[cfg(any(test, feature = "test-hooks"))]
            {
                waited_for_global |= state.global_in_flight >= self.limits.global_parallelism;
                waited_for_class |= match class {
                    HeavyIoBudgetClass::TempLocal => {
                        state.temp_local_in_flight >= self.limits.temp_local_parallelism
                    }
                    HeavyIoBudgetClass::Right => {
                        state.right_in_flight >= self.limits.right_parallelism
                    }
                };
            }
            state = self.changed.wait(state).unwrap();
        }

        #[cfg(any(test, feature = "test-hooks"))]
        if waited_for_global || waited_for_class {
            let waited = wait_started_at.elapsed();
            if waited_for_global {
                recorder.record_gate_global_wait(stage, waited);
            }
            if waited_for_class {
                recorder.record_gate_class_wait(stage, class, waited);
            }
        }

        state.global_in_flight += 1;
        match class {
            HeavyIoBudgetClass::TempLocal => state.temp_local_in_flight += 1,
            HeavyIoBudgetClass::Right => state.right_in_flight += 1,
        }
        #[cfg(any(test, feature = "test-hooks"))]
        recorder.record_gate_in_flight(
            state.global_in_flight,
            state.temp_local_in_flight,
            state.right_in_flight,
        );
        drop(state);

        HeavyIoPermit { gate: self, class }
    }

    fn can_acquire(&self, class: HeavyIoBudgetClass, state: &HeavyIoGateState) -> bool {
        if state.global_in_flight >= self.limits.global_parallelism {
            return false;
        }

        match class {
            HeavyIoBudgetClass::TempLocal => {
                state.temp_local_in_flight < self.limits.temp_local_parallelism
            }
            HeavyIoBudgetClass::Right => state.right_in_flight < self.limits.right_parallelism,
        }
    }

    pub(super) fn try_diagnostic_snapshot(&self) -> Option<HeavyIoDiagnosticSnapshot> {
        let state = match self.state.try_lock() {
            Ok(state) => state,
            Err(TryLockError::WouldBlock) => return None,
            Err(TryLockError::Poisoned(error)) => error.into_inner(),
        };
        Some(HeavyIoDiagnosticSnapshot {
            global_in_flight: saturating_u64(state.global_in_flight),
            temp_local_in_flight: saturating_u64(state.temp_local_in_flight),
            right_in_flight: saturating_u64(state.right_in_flight),
        })
    }
}

fn saturating_u64(value: usize) -> u64 {
    u64::try_from(value).unwrap_or(u64::MAX)
}

impl Drop for HeavyIoPermit<'_> {
    fn drop(&mut self) {
        let mut state = self.gate.state.lock().unwrap();
        state.global_in_flight = state.global_in_flight.saturating_sub(1);
        match self.class {
            HeavyIoBudgetClass::TempLocal => {
                state.temp_local_in_flight = state.temp_local_in_flight.saturating_sub(1);
            }
            HeavyIoBudgetClass::Right => {
                state.right_in_flight = state.right_in_flight.saturating_sub(1);
            }
        }
        drop(state);
        self.gate.changed.notify_all();
    }
}
