use std::sync::{Arc, Condvar, Mutex};
use std::time::Instant;

use super::super::{JobRuntime, WorkerJob};
use crate::AtIo;
use crate::CacheConfig;
use crate::CacheError;
use crate::cache::Cache;
use crate::cache::state::CacheRuntimeState;
use crate::flush::FlushPolicy;
use crate::touched::TouchedLayout;

impl<R: AtIo + 'static> Cache<R> {
    pub(super) fn run_scheduler_worker(
        config: CacheConfig,
        layout: TouchedLayout,
        state: Arc<Mutex<CacheRuntimeState>>,
        state_changed: Arc<Condvar>,
        block_local_changed: Arc<Condvar>,
        resident_admission_changed: Arc<Condvar>,
        producer_changed: Arc<Condvar>,
        jobs: Arc<JobRuntime>,
    ) {
        let wait_duration = config.dirty_scan_interval;
        let mut scan_due = false;

        loop {
            let mut state_guard = state.lock().unwrap();
            loop {
                if state_guard.stop_requested {
                    return;
                }

                if Self::dispatch_flush_batch(&config, &mut state_guard, &jobs) {
                    break;
                }

                if scan_due || state_guard.force_flush_requested {
                    let produced = Self::run_producer_scan(&config, &layout, &mut state_guard)
                        .expect("cache producer scan must preserve invariants");
                    scan_due = false;
                    #[cfg(any(test, feature = "test-hooks"))]
                    crate::test_support::scheduler_probe::record_scan(&producer_changed);
                    // 扫描本身不一定改变任何状态：容量不足、全部在退避、或者根本没有
                    // 可搬运的脏块时，无条件唤醒等待者会让“被唤醒 → 再通知调度器 →
                    // 再扫描”形成两个本地线程之间的空转。只有真正清掉 force、并且
                    // 已经静默时才通知，那才是等待者需要看到的状态变化。
                    if state_guard.force_flush_requested
                        && Self::nothing_left_to_flush(&state_guard)
                    {
                        state_guard.force_flush_requested = false;
                        if state_guard.is_quiescent() {
                            #[cfg(any(test, feature = "test-hooks"))]
                            crate::test_support::scheduler_probe::record_notification(
                                &producer_changed,
                            );
                            Self::notify_runtime_condvars(
                                &state_changed,
                                &block_local_changed,
                                &resident_admission_changed,
                            );
                        }
                    }
                    if produced > 0 {
                        // 有新数据进 pending，回到循环顶部先尝试派发。
                        continue;
                    }
                }
                // 扫描可能因为容量停下，而当前已经没有 inflight：立刻派发一个最老
                // 范围。若 take_batch 因为全部范围都在失败退避中而选不出来，它会
                // 清掉一次性的后台压力，下面按 next_due_in 正常等待，避免 force
                // 扫描与 pressure 互相触发形成空转。
                if state_guard.flush.has_producer_capacity_pressure()
                    && Self::dispatch_flush_batch(&config, &mut state_guard, &jobs)
                {
                    break;
                }

                // 有 inflight 时不需要按 TTL 唤醒：ack 会 notify 本线程。
                let wait = if state_guard.flush.inflight_range_count() == 0 {
                    match state_guard.flush.next_due_in(Instant::now()) {
                        Some(due) => wait_duration.min(due),
                        None => wait_duration,
                    }
                } else {
                    wait_duration
                };
                let wait_result = producer_changed.wait_timeout(state_guard, wait).unwrap();
                state_guard = wait_result.0;
                if wait_result.1.timed_out() {
                    scan_due = true;
                }
            }
            drop(state_guard);
            #[cfg(any(test, feature = "test-hooks"))]
            crate::test_support::scheduler_probe::record_notification(&producer_changed);
            Self::notify_runtime_condvars(
                &state_changed,
                &block_local_changed,
                &resident_admission_changed,
            );
        }
    }

    /// 在 `inflight` 为空时选一批 pending 范围交给 send worker。
    ///
    /// 返回 `true` 表示确实派发了；调用方负责跳出内层循环。`take_batch` 在
    /// 选不出范围时会清掉一次性的后台容量压力。
    fn dispatch_flush_batch(
        config: &CacheConfig,
        state: &mut CacheRuntimeState,
        jobs: &JobRuntime,
    ) -> bool {
        if state.flush.inflight_range_count() != 0 || state.flush.pending_range_count() == 0 {
            return false;
        }
        let force = state.force_flush_requested;
        let batch = state.flush.take_batch(
            Instant::now(),
            force,
            config.flush_pending_limit_bytes,
            config.flush_batch_max_bytes,
        );
        if batch.is_empty() {
            return false;
        }
        for range in batch {
            jobs.push_send(WorkerJob::FlushRange { range });
        }
        true
    }

    fn nothing_left_to_flush(state: &CacheRuntimeState) -> bool {
        state.flush.is_idle() && !state.resident.has_dirty_blocks()
    }

    /// 把 resident 的脏块刷进 flush pending。
    ///
    /// flush 自己负责 TTL、容量和派发，这里只做 resident → flush 的搬运。
    fn run_producer_scan(
        config: &CacheConfig,
        layout: &TouchedLayout,
        state: &mut CacheRuntimeState,
    ) -> Result<usize, CacheError> {
        let policy = FlushPolicy::Hold {
            ttl: config.flush_merge_ttl,
        };
        let mut produced = 0usize;

        while let Some(block_index) = state.resident.select_snapshot_candidate(|_| true) {
            let block_base = layout.block_base(block_index)?;
            let ranges = Self::resident_dirty_ranges(state, block_index, block_base)?;
            if ranges.is_empty() {
                state.resident.clear_dirty_ranges(block_index)?;
                continue;
            }
            if !Self::try_submit_flush_ranges(
                state,
                &ranges,
                policy,
                config.flush_pending_limit_bytes,
            ) {
                break;
            }
            state.resident.clear_dirty_ranges(block_index)?;
            produced += 1;
        }

        Ok(produced)
    }

    /// scheduler 侧的提交：与 inflight 重叠或超出 pending 容量时直接放弃，
    /// 下一轮再试。
    ///
    /// 后台扫描和前台提交遵守同一个容量上限。容量不足时扫描停止本轮，并给
    /// 调度器留下“需要派发一个最老范围”的压力信号；否则扫描会持续把脏块
    /// 搬进 pending，直到内存上限失效。
    pub(in crate::cache) fn try_submit_flush_ranges(
        state: &mut CacheRuntimeState,
        ranges: &[(u64, Vec<u8>)],
        policy: FlushPolicy,
        pending_limit_bytes: usize,
    ) -> bool {
        let overlaps = ranges.iter().any(|(start, data)| {
            state
                .flush
                .overlaps_inflight(*start, *start + data.len() as u64)
        });
        if overlaps {
            return false;
        }
        let new_bytes: usize = ranges.iter().map(|(_, data)| data.len()).sum();
        let pending_bytes = state.flush.pending_bytes();
        // 与前台 `flush_capacity_blocked` 一致：单个超过上限的提交在 pending
        // 为空时放行，避免永久阻塞。
        if pending_bytes > 0 && pending_bytes.saturating_add(new_bytes) > pending_limit_bytes {
            state.flush.begin_producer_capacity_pressure();
            return false;
        }
        let now = Instant::now();
        for (start, data) in ranges {
            state.flush.submit(*start, data, policy, now);
        }
        if !ranges.is_empty() {
            state.note_remote_mutation();
        }
        true
    }
}
