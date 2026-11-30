use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

use super::super::{JobRuntime, WorkerJob};
use crate::AtIo;
use crate::CacheConfig;
use crate::CacheError;
use crate::cache::Cache;
use crate::cache::state::CacheRuntimeState;
use crate::pre_write::PreWriteFlushCause;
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
                    let batch = state_guard.flush.take_batch();
                    for range in batch {
                        jobs.push_send(WorkerJob::FlushRange { range });
                    }
                    break;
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

                let wait_result = producer_changed
                    .wait_timeout(state_guard, wait_duration)
                    .unwrap();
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
        state.flush.is_idle()
            && state.pre_write.is_quiescent()
            && !state.resident.has_dirty_blocks()
    }

    fn run_producer_scan(
        config: &CacheConfig,
        layout: &TouchedLayout,
        state: &mut CacheRuntimeState,
    ) -> Result<usize, CacheError> {
        let mut produced = 0usize;
        let now = Instant::now();
        let ttl = if state.force_flush_requested {
            Duration::ZERO
        } else {
            config.pre_write_ttl
        };
        let candidates = state.pre_write.select_expired_candidates(now, ttl);
        for block_index in candidates {
            if state
                .pre_write
                .lookup(block_index)
                .is_none_or(|lookup| lookup.has_reservation)
            {
                continue;
            }
            let Some((reservation, snapshot)) = state
                .pre_write
                .reserve_flush_submit(block_index, PreWriteFlushCause::WorkerExpired)?
            else {
                continue;
            };
            let block_base = layout.block_base(block_index)?;
            let ranges = Self::snapshot_ranges(block_base, &snapshot);
            if !Self::try_submit_flush_ranges(state, &ranges) {
                state
                    .pre_write
                    .cancel_reservation(reservation.block_index, reservation.reservation_id)?;
                continue;
            }
            super::super::transitions::finish_pre_write_flush_submit(state, &reservation)?;
            produced += 1;
        }

        loop {
            let Some(block_index) = state.resident.select_snapshot_candidate(|_| true) else {
                break;
            };
            let block_base = layout.block_base(block_index)?;
            let ranges = Self::resident_dirty_ranges(state, block_index, block_base)?;
            if ranges.is_empty() {
                state.resident.clear_dirty_ranges(block_index)?;
                continue;
            }
            if !Self::try_submit_flush_ranges(state, &ranges) {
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
    ) -> bool {
        let overlaps = ranges.iter().any(|(start, data)| {
            state
                .flush
                .overlaps_inflight(*start, *start + data.len() as u64)
        });
        if overlaps {
            return false;
        }
        for (start, data) in ranges {
            state.flush.submit(*start, data);
        }
        true
    }
}
