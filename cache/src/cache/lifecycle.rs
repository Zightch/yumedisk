use std::time::{Duration, Instant};

use super::Cache;
use crate::{AtIo, CacheError};

impl<R: AtIo + 'static> Cache<R> {
    /// 请求调度器忽略 TTL 立即 flush。
    ///
    /// 只在首次设置 `force_flush_requested`、或调度器清掉它之后确实又有可 flush
    /// 的工作时唤醒调度器。远端写阻塞时，等待者每次从条件变量醒来都重新通知
    /// 会让等待者与调度器互相唤醒、持续空转；真正需要等待的是实际的队列状态
    /// 变化（ack/requeue/派发），那些路径自己会通知。
    fn request_force_flush(
        &self,
        state: &mut super::state::CacheRuntimeState,
        already_requested: &mut bool,
    ) {
        if state.force_flush_requested {
            return;
        }
        state.force_flush_requested = true;
        let has_flushable_work = !state.flush.is_idle() || state.resident.has_dirty_blocks();
        if *already_requested && !has_flushable_work {
            // 调度器刚清掉 force 且队列里只剩远端加载之类的工作：不要再踢一脚，
            // 否则会和调度器的周期性扫描形成空转。等加载完成通知即可。
            return;
        }
        *already_requested = true;
        #[cfg(any(test, feature = "test-hooks"))]
        crate::test_support::scheduler_probe::record_notification(&self.producer_changed);
        self.notify_runtime_waiters();
        self.producer_changed.notify_one();
        self.jobs.notify_all();
    }

    pub fn wait_for_quiesce(&self, timeout: Duration) -> Result<(), CacheError> {
        let deadline = Instant::now()
            .checked_add(timeout)
            .ok_or(CacheError::TimedOut {
                operation: "cache quiesce",
                timeout,
            })?;
        let mut state = self.state.lock().unwrap();
        let mut force_requested = false;
        loop {
            if state.is_quiescent() {
                return Ok(());
            }

            // 静默语义是“写到远端”，不是“等 TTL 到期”，所以这里也忽略合并窗口。
            self.request_force_flush(&mut state, &mut force_requested);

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
        let mut force_requested = false;
        loop {
            if state.is_quiescent() {
                return Ok(());
            }
            if state.stop_requested {
                return Err(CacheError::Stopped);
            }

            self.request_force_flush(&mut state, &mut force_requested);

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
                self.producer_changed.notify_all();
                self.jobs.notify_all();
            }
            Err(poisoned) => {
                let mut state = poisoned.into_inner();
                state.stop_requested = true;
                self.state_changed.notify_all();
                self.block_local_changed.notify_all();
                self.resident_admission_changed.notify_all();
                self.producer_changed.notify_all();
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
