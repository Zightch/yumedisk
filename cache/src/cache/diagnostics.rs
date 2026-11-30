use std::sync::Mutex;
use std::sync::TryLockError;
use std::sync::Weak;

use super::heavy_io_gate::HeavyIoGate;
use super::orchestration::JobRuntime;
use super::state::CacheRuntimeState;
use crate::CacheDiagnosticSnapshot;

#[derive(Debug, Clone)]
pub struct CacheDiagnosticHandle {
    state: Weak<Mutex<CacheRuntimeState>>,
    jobs: Weak<JobRuntime>,
    heavy_io: Weak<HeavyIoGate>,
    block_size: u64,
}

impl CacheDiagnosticHandle {
    pub(super) fn new(
        state: Weak<Mutex<CacheRuntimeState>>,
        jobs: Weak<JobRuntime>,
        heavy_io: Weak<HeavyIoGate>,
        block_size: u64,
    ) -> Self {
        Self {
            state,
            jobs,
            heavy_io,
            block_size,
        }
    }

    pub fn try_snapshot(&self) -> CacheDiagnosticSnapshot {
        let mut snapshot = CacheDiagnosticSnapshot::default();
        if let Some(state) = self.state.upgrade() {
            snapshot.cache_alive = true;
            match state.try_lock() {
                Ok(state) => fill_state(&mut snapshot, &state, self.block_size),
                Err(TryLockError::WouldBlock) => {}
                Err(TryLockError::Poisoned(error)) => {
                    fill_state(&mut snapshot, &error.into_inner(), self.block_size)
                }
            }
        }
        if let Some(jobs) = self.jobs.upgrade()
            && let Some(queues) = jobs.try_diagnostic_snapshot()
        {
            snapshot.job_queues_available = true;
            snapshot.exec_queue_depth = queues.exec_depth;
            snapshot.send_queue_depth = queues.send_depth;
            snapshot.oldest_exec_job_age_micros = queues.oldest_exec_age_micros;
            snapshot.oldest_send_job_age_micros = queues.oldest_send_age_micros;
        }
        if let Some(heavy_io) = self.heavy_io.upgrade()
            && let Some(state) = heavy_io.try_diagnostic_snapshot()
        {
            snapshot.heavy_io_available = true;
            snapshot.heavy_io_global_in_flight = state.global_in_flight;
            snapshot.heavy_io_right_in_flight = state.right_in_flight;
        }
        snapshot
    }
}

fn fill_state(snapshot: &mut CacheDiagnosticSnapshot, state: &CacheRuntimeState, block_size: u64) {
    let activity = state.activity_snapshot(block_size);
    snapshot.state_available = true;
    snapshot.dirty_block_count = saturating_u64(activity.dirty_block_count);
    snapshot.pre_write_count = saturating_u64(activity.pre_write_count);
    snapshot.flush_pending_range_count = saturating_u64(state.flush.pending_range_count());
    snapshot.flush_inflight_range_count = saturating_u64(state.flush.inflight_range_count());
    snapshot.flush_pending_bytes = saturating_u64(state.flush.pending_bytes());
    snapshot.flush_inflight_bytes = saturating_u64(state.flush.inflight_bytes());
    snapshot.force_flush_requested = state.force_flush_requested;
    snapshot.stop_requested = state.stop_requested;
}

fn saturating_u64(value: usize) -> u64 {
    u64::try_from(value).unwrap_or(u64::MAX)
}
