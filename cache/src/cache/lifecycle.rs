use std::time::{Duration, Instant};

use super::Cache;
use crate::{AtIo, CacheError};

impl<R: AtIo + 'static> Cache<R> {
    pub fn wait_for_quiesce(&self, timeout: Duration) -> Result<(), CacheError> {
        let deadline = Instant::now()
            .checked_add(timeout)
            .ok_or(CacheError::TimedOut {
                operation: "cache quiesce",
                timeout,
            })?;
        let mut state = self.state.lock().unwrap();
        loop {
            if state.is_quiescent() {
                return Ok(());
            }

            let now = Instant::now();
            if now >= deadline {
                return Err(CacheError::TimedOut {
                    operation: "cache quiesce",
                    timeout,
                });
            }

            let remaining = deadline.saturating_duration_since(now);
            let wait_result = self.state_changed.wait_timeout(state, remaining).unwrap();
            state = wait_result.0;
            if wait_result.1.timed_out() && !state.is_quiescent() {
                return Err(CacheError::TimedOut {
                    operation: "cache quiesce",
                    timeout,
                });
            }
        }
    }

    pub fn flush_and_wait(&self, timeout: Duration) -> Result<(), CacheError> {
        let deadline = Instant::now()
            .checked_add(timeout)
            .ok_or(CacheError::TimedOut {
                operation: "cache flush",
                timeout,
            })?;
        let mut state = self.state.lock().unwrap();
        loop {
            if state.is_quiescent() {
                return Ok(());
            }
            if state.stop_requested {
                return Err(CacheError::Stopped);
            }

            state.force_flush_requested = true;
            self.notify_runtime_waiters();
            self.producer_changed.notify_one();
            self.send_changed.notify_all();
            self.jobs.notify_all();

            let now = Instant::now();
            if now >= deadline {
                return Err(CacheError::TimedOut {
                    operation: "cache flush",
                    timeout,
                });
            }

            let remaining = deadline.saturating_duration_since(now);
            let wait_result = self.state_changed.wait_timeout(state, remaining).unwrap();
            state = wait_result.0;
            if wait_result.1.timed_out() && !state.is_quiescent() {
                return Err(CacheError::TimedOut {
                    operation: "cache flush",
                    timeout,
                });
            }
        }
    }
}

impl<R> Drop for Cache<R> {
    fn drop(&mut self) {
        self.jobs.request_stop();
        match self.state.lock() {
            Ok(mut state) => {
                state.stop_requested = true;
                self.state_changed.notify_all();
                self.block_local_changed.notify_all();
                self.resident_admission_changed.notify_all();
                self.temp_budget_changed.notify_all();
                self.producer_changed.notify_all();
                self.send_changed.notify_all();
                self.jobs.notify_all();
            }
            Err(poisoned) => {
                let mut state = poisoned.into_inner();
                state.stop_requested = true;
                self.state_changed.notify_all();
                self.block_local_changed.notify_all();
                self.resident_admission_changed.notify_all();
                self.temp_budget_changed.notify_all();
                self.producer_changed.notify_all();
                self.send_changed.notify_all();
                self.jobs.notify_all();
            }
        }
        match self.workers.lock() {
            Ok(mut workers) => {
                let workers = std::mem::take(&mut *workers);
                for worker in workers {
                    let _ = worker.join();
                }
            }
            Err(poisoned) => {
                let mut workers = poisoned.into_inner();
                let workers = std::mem::take(&mut *workers);
                for worker in workers {
                    let _ = worker.join();
                }
            }
        }
    }
}
