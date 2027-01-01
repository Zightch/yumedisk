use crate::cache::{Runtime, state::CacheRuntimeState};
use crate::flush::Submission;
use crate::{ByteIo, CacheError};
use std::time::Instant;

impl<R: ByteIo> Runtime<R> {
    pub(super) fn run_scheduler_worker(&self) {
        let wait_duration = self.config.dirty_scan_interval;
        let mut last_scan = Instant::now();

        loop {
            let mut state_guard = self.state.lock().unwrap();
            loop {
                if state_guard.stop_requested {
                    return;
                }

                // 新提交和 ack 不能把周期扫描推迟到下一个完整周期。
                let scan_due = last_scan.elapsed() >= wait_duration;
                if scan_due || state_guard.force_flush_requested {
                    self.run_producer_scan(&mut state_guard)
                        .expect("cache producer scan must preserve invariants");
                    last_scan = Instant::now();
                    #[cfg(any(test, feature = "test-hooks"))]
                    crate::test_support::scheduler_probe::record_scan(&self.producer_changed);
                    // 扫描本身不一定改变任何状态：容量不足、全部在退避、或者根本没有
                    // 可搬运的脏块时，无条件唤醒等待者会让“被唤醒 → 再通知调度器 →
                    // 再扫描”形成两个本地线程之间的空转。只有真正清掉 force、并且
                    // 已经静默时才通知，那才是等待者需要看到的状态变化。
                    if state_guard.force_flush_requested && !state_guard.has_dirty_data() {
                        state_guard.force_flush_requested = false;
                        if state_guard.is_quiescent() {
                            #[cfg(any(test, feature = "test-hooks"))]
                            crate::test_support::scheduler_probe::record_notification(
                                &self.producer_changed,
                            );
                            self.state_changed.notify_all();
                        }
                    }
                }
                if self.dispatch_flush_batch(&mut state_guard) {
                    break;
                }
                let until_scan = wait_duration.saturating_sub(last_scan.elapsed());
                // 有 inflight 时不需要按 TTL 唤醒：ack 会 notify 本线程。
                let wait = if state_guard.flush.inflight_range_count() == 0 {
                    match state_guard.flush.next_due_in(Instant::now()) {
                        Some(due) => until_scan.min(due),
                        None => until_scan,
                    }
                } else {
                    until_scan
                };
                state_guard = self
                    .producer_changed
                    .wait_timeout(state_guard, wait)
                    .unwrap()
                    .0;
            }
            drop(state_guard);
            #[cfg(any(test, feature = "test-hooks"))]
            crate::test_support::scheduler_probe::record_notification(&self.producer_changed);
            self.state_changed.notify_all();
        }
    }

    /// 在 `inflight` 为空时选一批 pending 范围交给 send worker。
    ///
    /// 返回 `true` 表示确实派发了；调用方负责跳出内层循环。`take_batch` 在
    /// 选不出范围时会清掉一次性的后台容量压力。
    fn dispatch_flush_batch(&self, state: &mut CacheRuntimeState) -> bool {
        if state.flush.inflight_range_count() != 0 || state.flush.pending_range_count() == 0 {
            return false;
        }
        let force = state.force_flush_requested;
        let batch = state.flush.take_batch(
            Instant::now(),
            force,
            self.config.flush_pending_limit_bytes,
            self.config.flush_batch_max_bytes,
        );
        if batch.is_empty() {
            return false;
        }
        for range in batch {
            self.jobs.send.push(range);
        }
        true
    }

    fn run_producer_scan(&self, state: &mut CacheRuntimeState) -> Result<(), CacheError> {
        for index in state.resident.dirty_candidates() {
            match state.submit_dirty(index, self.layout.block_base(index)?, &self.config)? {
                Submission::Accepted => {}
                Submission::Inflight => break,
                Submission::Capacity => {
                    state.flush.begin_producer_capacity_pressure();
                    break;
                }
            }
        }
        Ok(())
    }
}
