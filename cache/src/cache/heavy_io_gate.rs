#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{HeavyIoRecorder, HeavyIoStage};
use std::sync::{Condvar, Mutex};

/// 所有同步后端读写共享一个预算，写线程数不限制读。
pub(super) const IO_PARALLELISM: usize = 4;

#[derive(Debug, Default)]
pub(super) struct HeavyIoGate {
    in_flight: Mutex<usize>,
    changed: Condvar,
}

pub(super) struct Permit<'a>(&'a HeavyIoGate);

impl HeavyIoGate {
    pub(super) fn acquire(
        &self,
        #[cfg(any(test, feature = "test-hooks"))] stage: HeavyIoStage,
        #[cfg(any(test, feature = "test-hooks"))] recorder: &HeavyIoRecorder,
    ) -> Permit<'_> {
        let count = self.in_flight.lock().unwrap();
        #[cfg(any(test, feature = "test-hooks"))]
        let start = (*count >= IO_PARALLELISM).then(std::time::Instant::now);
        let mut count = self
            .changed
            .wait_while(count, |n| *n >= IO_PARALLELISM)
            .unwrap();
        *count += 1;
        #[cfg(any(test, feature = "test-hooks"))]
        {
            if let Some(start) = start {
                recorder.record_gate_global_wait(stage, start.elapsed());
            }
            recorder.record_gate_in_flight(*count);
        }
        Permit(self)
    }

    pub(super) fn try_in_flight(&self) -> Option<u64> {
        self.in_flight.try_lock().ok().map(|n| *n as u64)
    }
}

impl Drop for Permit<'_> {
    fn drop(&mut self) {
        *self.0.in_flight.lock().unwrap() -= 1;
        self.0.changed.notify_one();
    }
}
