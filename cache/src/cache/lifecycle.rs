use std::time::{Duration, Instant};

use super::{Cache, Runtime};
use crate::{ByteIo, CacheError};
use std::thread::JoinHandle;

impl<R: ByteIo + 'static> Runtime<R> {
    pub(super) fn flush_and_wait(&self, timeout: Duration) -> Result<(), CacheError> {
        let timed_out = || CacheError::TimedOut {
            operation: "cache flush",
            timeout,
        };
        let deadline = Instant::now().checked_add(timeout).ok_or_else(timed_out)?;
        let mut state = self.state.lock().unwrap();
        while !state.is_quiescent() {
            state.ensure_running()?;
            // 只在有写回工作且尚未请求时通知。仅剩加载时由加载完成唤醒。
            if !state.force_flush_requested && state.has_dirty_data() {
                state.force_flush_requested = true;
                #[cfg(any(test, feature = "test-hooks"))]
                crate::test_support::scheduler_probe::record_notification(&self.producer_changed);
                self.producer_changed.notify_one();
            }
            let remaining = deadline.saturating_duration_since(Instant::now());
            if remaining.is_zero() {
                return Err(timed_out());
            }
            state = self.state_changed.wait_timeout(state, remaining).unwrap().0;
        }
        Ok(())
    }
}

impl<R> Runtime<R> {
    pub(super) fn shutdown(&self, workers: Vec<JoinHandle<()>>) {
        {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            state.stop_requested = true;
            self.producer_changed.notify_one();
        }
        self.jobs.stop();
        for worker in workers {
            let _ = worker.join();
        }
    }
}

impl<R> Drop for Cache<R> {
    fn drop(&mut self) {
        self.runtime.shutdown(std::mem::take(&mut self.workers));
    }
}
