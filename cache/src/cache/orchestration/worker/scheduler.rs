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

                if state_guard.flush.inflight_range_count() == 0
                    && state_guard.flush.pending_range_count() > 0
                {
                    let force = state_guard.force_flush_requested;
                    let batch = state_guard.flush.take_batch(
                        Instant::now(),
                        force,
                        config.flush_pending_limit_bytes,
                        config.flush_batch_max_bytes,
                    );
                    if !batch.is_empty() {
                        for range in batch {
                            jobs.push_send(WorkerJob::FlushRange { range });
                        }
                        break;
                    }
                }

                let mut produced = 0usize;
                if scan_due || state_guard.force_flush_requested {
                    produced = Self::run_producer_scan(&config, &layout, &mut state_guard)
                        .expect("cache producer scan must preserve invariants");
                    scan_due = false;
                    Self::notify_runtime_condvars(
                        &state_changed,
                        &block_local_changed,
                        &resident_admission_changed,
                    );
                    if state_guard.force_flush_requested
                        && Self::nothing_left_to_flush(&state_guard)
                    {
                        state_guard.force_flush_requested = false;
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
            Self::notify_runtime_condvars(
                &state_changed,
                &block_local_changed,
                &resident_admission_changed,
            );
        }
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
            if !Self::try_submit_flush_ranges(state, &ranges, policy) {
                break;
            }
            state.resident.clear_dirty_ranges(block_index)?;
            produced += 1;
        }

        Ok(produced)
    }

    /// scheduler 侧的提交：与 inflight 重叠时直接放弃，下一轮再试。
    pub(in crate::cache) fn try_submit_flush_ranges(
        state: &mut CacheRuntimeState,
        ranges: &[(u64, Vec<u8>)],
        policy: FlushPolicy,
    ) -> bool {
        let overlaps = ranges.iter().any(|(start, data)| {
            state
                .flush
                .overlaps_inflight(*start, *start + data.len() as u64)
        });
        if overlaps {
            return false;
        }
        let now = Instant::now();
        for (start, data) in ranges {
            state.flush.submit(*start, data, policy, now);
        }
        true
    }
}
