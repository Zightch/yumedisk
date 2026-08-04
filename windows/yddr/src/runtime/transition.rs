use std::sync::Condvar;
use std::sync::Mutex;
use std::time::Instant;

#[derive(Default)]
pub(crate) struct TransitionGate {
    busy: Mutex<bool>,
    changed: Condvar,
}

impl TransitionGate {
    pub(crate) fn acquire_until(&self, deadline: Instant) -> Option<TransitionGuard<'_>> {
        let mut busy = self
            .busy
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        while *busy {
            let now = Instant::now();
            if now >= deadline {
                return None;
            }
            let wait = deadline.saturating_duration_since(now);
            let (next_busy, timeout) = self
                .changed
                .wait_timeout(busy, wait)
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            busy = next_busy;
            if timeout.timed_out() && *busy {
                return None;
            }
        }
        *busy = true;
        Some(TransitionGuard { gate: self })
    }
}

pub(crate) struct TransitionGuard<'a> {
    gate: &'a TransitionGate,
}

impl Drop for TransitionGuard<'_> {
    fn drop(&mut self) {
        let mut busy = self
            .gate
            .busy
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        *busy = false;
        self.gate.changed.notify_all();
    }
}
