use super::Runtime;
use super::state::CacheRuntimeState;
use crate::CacheDiagnosticSnapshot;
use std::sync::{Arc, Weak};
use std::time::Instant;

#[derive(Debug, Clone)]
pub struct CacheDiagnosticHandle(Weak<dyn DiagnosticSource>);

pub(super) trait DiagnosticSource: Send + Sync {
    fn snapshot(&self) -> CacheDiagnosticSnapshot;
}

impl CacheDiagnosticHandle {
    pub(super) fn new(runtime: Arc<dyn DiagnosticSource>) -> Self {
        Self(Arc::downgrade(&runtime))
    }

    /// 逐项尝试读取，未取得锁的分组不可用；不持有运行时强引用。
    pub fn try_snapshot(&self) -> CacheDiagnosticSnapshot {
        self.0
            .upgrade()
            .map(|runtime| runtime.snapshot())
            .unwrap_or_default()
    }
}

impl<R: Send + Sync> DiagnosticSource for Runtime<R> {
    fn snapshot(&self) -> CacheDiagnosticSnapshot {
        let mut snapshot = CacheDiagnosticSnapshot {
            cache_alive: true,
            ..Default::default()
        };
        let state = match self.state.try_lock() {
            Ok(state) => Some(state),
            Err(std::sync::TryLockError::Poisoned(err)) => Some(err.into_inner()),
            Err(std::sync::TryLockError::WouldBlock) => None,
        };
        if let Some(state) = state {
            fill_state(
                &mut snapshot,
                &state,
                self.layout.block_size_u64(),
                self.config.flush_pending_limit_bytes as u64,
            );
        }
        if let Some((exec, exec_age)) = self.jobs.exec.try_snapshot()
            && let Some((send, send_age)) = self.jobs.send.try_snapshot()
        {
            snapshot.job_queues_available = true;
            snapshot.exec_queue_depth = exec;
            snapshot.send_queue_depth = send;
            snapshot.oldest_exec_job_age_micros = exec_age;
            snapshot.oldest_send_job_age_micros = send_age;
        }
        if let Some(in_flight) = self.heavy_io_gate.try_in_flight() {
            snapshot.heavy_io_available = true;
            snapshot.heavy_io_in_flight = in_flight;
        }
        snapshot
    }
}

fn fill_state(
    snapshot: &mut CacheDiagnosticSnapshot,
    state: &CacheRuntimeState,
    block_size: u64,
    flush_pending_limit_bytes: u64,
) {
    let now = Instant::now();
    snapshot.state_available = true;
    snapshot.dirty_block_count = saturating_u64(state.dirty_block_count(block_size));
    snapshot.flush_pending_range_count = saturating_u64(state.flush.pending_range_count());
    snapshot.flush_inflight_range_count = saturating_u64(state.flush.inflight_range_count());
    snapshot.flush_pending_bytes = saturating_u64(state.flush.pending_bytes());
    snapshot.flush_inflight_bytes = saturating_u64(state.flush.inflight_bytes());
    snapshot.flush_pending_limit_bytes = flush_pending_limit_bytes;
    snapshot.flush_oldest_pending_age_micros =
        u64::try_from(state.flush.oldest_pending_age(now).as_micros()).unwrap_or(u64::MAX);
    snapshot.flush_due_range_count = saturating_u64(state.flush.due_range_count(now));
    snapshot.force_flush_requested = state.force_flush_requested;
    snapshot.stop_requested = state.stop_requested;
}

fn saturating_u64(value: usize) -> u64 {
    u64::try_from(value).unwrap_or(u64::MAX)
}
