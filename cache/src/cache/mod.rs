mod diagnostics;
mod execution;
pub(crate) mod heavy_io_gate;
mod lifecycle;
mod orchestration;
mod state;
#[cfg(test)]
mod tests;

pub use self::diagnostics::CacheDiagnosticHandle;
#[allow(unused_imports)]
pub(crate) use self::state::TempLifecycle;
#[allow(unused_imports)]
pub(crate) use self::state::TempOpKind;

use std::sync::{Arc, Condvar, Mutex};
use std::thread::JoinHandle;
use std::time::Duration;

use self::heavy_io_gate::HeavyIoGate;
use self::orchestration::JobRuntime;
use self::state::CacheRuntimeState;
use crate::CacheActivitySnapshot;
use crate::deps::CacheDeps;
use crate::resident::TwoQueueResident;
#[cfg(test)]
use crate::temp::TempStore;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{
    ActiveTempOpSnapshot, CacheSnapshot, HeavyIoStatsSnapshot, HookPoint,
    PreWriteSnapshot as DebugPreWriteSnapshot, SpilledDirtySnapshot, TempConcurrencySnapshot,
    TempFailureController, TempIoLogEntry, TempIoStats, TestHooks, WaitStatsSnapshot,
};
use crate::touched::TouchedLayout;
use crate::{AtIo, CacheConfig, CacheError};

pub(crate) const MIN_DIRTY_SCAN_INTERVAL: Duration = Duration::from_millis(100);
#[derive(Debug)]
pub struct Cache<R> {
    config: CacheConfig,
    layout: TouchedLayout,
    state: Arc<Mutex<CacheRuntimeState>>,
    state_changed: Arc<Condvar>,
    block_local_changed: Arc<Condvar>,
    resident_admission_changed: Arc<Condvar>,
    temp_budget_changed: Arc<Condvar>,
    producer_changed: Arc<Condvar>,
    send_changed: Arc<Condvar>,
    jobs: Arc<JobRuntime>,
    heavy_io_gate: Arc<HeavyIoGate>,
    #[cfg(any(test, feature = "test-hooks"))]
    deps: CacheDeps,
    right: Arc<R>,
    workers: Mutex<Vec<JoinHandle<()>>>,
}

impl<R: AtIo + 'static> Cache<R> {
    pub fn new(config: CacheConfig, right: R) -> Result<Self, CacheError> {
        let deps = CacheDeps::new(&config);
        Self::build(config, right, deps)
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn new_for_test(
        config: CacheConfig,
        right: R,
        hooks: TestHooks,
    ) -> Result<Self, CacheError> {
        let deps = CacheDeps::new(&config).with_test_hooks(hooks);
        Self::build(config, right, deps)
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn new_for_test_with_temp_failures(
        config: CacheConfig,
        right: R,
        hooks: TestHooks,
        temp_failures: TempFailureController,
    ) -> Result<Self, CacheError> {
        let deps = CacheDeps::new(&config)
            .with_test_hooks(hooks)
            .with_temp_failures(temp_failures);
        Self::build(config, right, deps)
    }

    fn build(config: CacheConfig, right: R, deps: CacheDeps) -> Result<Self, CacheError> {
        let config = Self::normalize_config(config);
        if config.temp_slots == 0 {
            return Err(CacheError::InvalidConfig(
                "temp_slots must be greater than 0",
            ));
        }
        if config.temp_io_parallelism == 0 {
            return Err(CacheError::InvalidConfig(
                "temp_io_parallelism must be greater than 0",
            ));
        }
        if config.pre_write_slots == 0 {
            return Err(CacheError::InvalidConfig(
                "pre_write_slots must be greater than 0",
            ));
        }

        let layout = TouchedLayout::new(config.block_size_bytes)?;
        let state = Arc::new(Mutex::new(CacheRuntimeState::new(
            TwoQueueResident::new(
                config.fifo_capacity_blocks,
                config.lru_capacity_blocks,
                layout.block_size_usize()?,
            )?,
            crate::pre_write::PreWriteCatalog::new(
                layout.block_size_usize()?,
                config.pre_write_slots,
            )?,
        )));
        let state_changed = Arc::new(Condvar::new());
        let block_local_changed = Arc::new(Condvar::new());
        let resident_admission_changed = Arc::new(Condvar::new());
        let temp_budget_changed = Arc::new(Condvar::new());
        let producer_changed = Arc::new(Condvar::new());
        let send_changed = Arc::new(Condvar::new());
        let jobs = Arc::new(JobRuntime::default());
        let heavy_io_gate = Arc::new(HeavyIoGate::new());
        let right = Arc::new(right);
        let workers = Self::spawn_workers(
            config.clone(),
            layout.clone(),
            Arc::clone(&state),
            Arc::clone(&state_changed),
            Arc::clone(&block_local_changed),
            Arc::clone(&resident_admission_changed),
            Arc::clone(&temp_budget_changed),
            Arc::clone(&producer_changed),
            Arc::clone(&send_changed),
            Arc::clone(&jobs),
            Arc::clone(&heavy_io_gate),
            deps.temp_clone(),
            Arc::clone(&right),
            #[cfg(any(test, feature = "test-hooks"))]
            deps.hooks().clone(),
            #[cfg(any(test, feature = "test-hooks"))]
            deps.temp_concurrency().clone(),
            #[cfg(any(test, feature = "test-hooks"))]
            deps.heavy_io().clone(),
        );
        Ok(Self {
            #[cfg(any(test, feature = "test-hooks"))]
            deps,
            config,
            layout,
            state,
            state_changed,
            block_local_changed,
            resident_admission_changed,
            temp_budget_changed,
            producer_changed,
            send_changed,
            jobs,
            heavy_io_gate,
            right,
            workers: Mutex::new(workers),
        })
    }

    fn normalize_config(mut config: CacheConfig) -> CacheConfig {
        if config.dirty_scan_interval < MIN_DIRTY_SCAN_INTERVAL {
            config.dirty_scan_interval = MIN_DIRTY_SCAN_INTERVAL;
        }
        if config.pre_write_ttl < MIN_DIRTY_SCAN_INTERVAL {
            config.pre_write_ttl = MIN_DIRTY_SCAN_INTERVAL;
        }
        config
    }

    pub fn config(&self) -> &CacheConfig {
        &self.config
    }

    pub fn right(&self) -> &R {
        self.right.as_ref()
    }

    pub fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), CacheError> {
        let touched_blocks = self.layout.touched_blocks(offset, buffer.len())?;
        let block_size = self.layout.block_size_usize()?;

        for touched in touched_blocks {
            self.read_touched_block(&touched, buffer, block_size)?;
        }

        Ok(())
    }

    pub fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), CacheError> {
        let touched_blocks = self.layout.touched_blocks(offset, data.len())?;
        let block_size = self.layout.block_size_usize()?;

        for touched in touched_blocks {
            self.write_touched_block(&touched, data, block_size)?;
        }

        Ok(())
    }

    pub fn activity_snapshot(&self) -> CacheActivitySnapshot {
        let state = self.state.lock().unwrap();
        state.activity_snapshot()
    }

    pub fn diagnostic_handle(&self) -> CacheDiagnosticHandle {
        CacheDiagnosticHandle::new(
            Arc::downgrade(&self.state),
            Arc::downgrade(&self.jobs),
            Arc::downgrade(&self.heavy_io_gate),
        )
    }

    fn notify_runtime_waiters(&self) {
        self.state_changed.notify_all();
        self.block_local_changed.notify_all();
        self.resident_admission_changed.notify_all();
    }

    #[cfg(test)]
    #[allow(dead_code)]
    fn notify_runtime_waiters_and_workers(&self) {
        self.notify_runtime_waiters();
        self.temp_budget_changed.notify_one();
        self.producer_changed.notify_one();
        self.send_changed.notify_all();
        self.jobs.notify_all();
    }

    #[allow(dead_code)]
    pub(crate) fn layout(&self) -> &TouchedLayout {
        &self.layout
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn debug_snapshot(&self) -> CacheSnapshot {
        let snapshot = {
            let state = self.state.lock().unwrap();
            let mut resident = state.resident.debug_snapshot();
            for block in &mut resident.blocks {
                block.has_resident_temp = state
                    .temp_catalog
                    .resident_temp
                    .contains_key(&block.block_index);
                block.resident_temp_lifecycle = state
                    .temp_catalog
                    .resident_temp
                    .get(&block.block_index)
                    .map(|temp| temp.lifecycle);
            }
            let mut spilled_dirty = state
                .temp_catalog
                .spilled_dirty
                .iter()
                .map(|(&block_index, spilled)| SpilledDirtySnapshot {
                    block_index,
                    valid_len: spilled.valid_len,
                    lifecycle: spilled.lifecycle,
                    reader_count: spilled.reader_count,
                })
                .collect::<Vec<_>>();
            spilled_dirty.sort_by_key(|block| block.block_index);

            let mut active_temp_ops = state
                .temp_catalog
                .active_temp_ops
                .iter()
                .map(|(&block_index, op)| ActiveTempOpSnapshot {
                    block_index,
                    kind: op.kind.into(),
                    claims_new_live_slot: op.claims_new_live_slot,
                })
                .collect::<Vec<_>>();
            active_temp_ops.sort_by_key(|op| (op.block_index, op.kind as u8));
            let mut active_temp_blocks = active_temp_ops
                .iter()
                .map(|op| op.block_index)
                .collect::<Vec<_>>();
            active_temp_blocks.sort_unstable();
            active_temp_blocks.dedup();
            let mut temp_installing_blocks = state
                .temp_catalog
                .temp_installing_to_resident
                .iter()
                .copied()
                .collect::<Vec<_>>();
            temp_installing_blocks.sort_unstable();
            let pre_write = state
                .pre_write
                .debug_snapshot()
                .into_iter()
                .map(|entry| DebugPreWriteSnapshot {
                    block_index: entry.block_index,
                    valid_len: entry.valid_len,
                    lifecycle: entry.lifecycle.into(),
                    is_full_block: entry.is_full_block,
                    has_reservation: entry.has_reservation,
                })
                .collect::<Vec<_>>();

            CacheSnapshot {
                resident,
                pre_write,
                spilled_dirty,
                active_temp_ops,
                active_temp_blocks,
                temp_installing_blocks,
                foreground_dirty_eviction_waiters: state.waiters.foreground_dirty_eviction_waiters,
                stop_requested: state.stop_requested,
            }
        };
        self.deps
            .hooks()
            .observe_state(HookPoint::DebugSnapshot, &snapshot);
        snapshot
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn take_temp_io_log(&self) -> Vec<TempIoLogEntry> {
        self.deps.temp().take_io_log()
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn temp_io_stats_snapshot(&self) -> TempIoStats {
        self.deps.temp().io_stats_snapshot()
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn wait_stats_snapshot(&self) -> WaitStatsSnapshot {
        self.deps.waits().snapshot()
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn temp_concurrency_snapshot(&self) -> TempConcurrencySnapshot {
        self.deps.temp_concurrency().snapshot()
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn heavy_io_stats_snapshot(&self) -> HeavyIoStatsSnapshot {
        self.deps.heavy_io().snapshot()
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn reset_heavy_io_stats(&self) {
        self.deps.heavy_io().reset();
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn reset_temp_concurrency(&self) {
        self.deps.temp_concurrency().reset();
    }

    #[cfg(test)]
    fn temp_store(&self) -> &TempStore {
        self.deps.temp()
    }

    #[cfg(test)]
    pub(crate) fn patch_resident_for_test(
        &self,
        block_index: u64,
        range: std::ops::Range<usize>,
        data: &[u8],
    ) -> Result<(), CacheError> {
        let mut state = self.state.lock().unwrap();
        state.resident.patch_ready_block(block_index, range, data)?;
        drop(state);
        self.notify_runtime_waiters();
        self.producer_changed.notify_one();
        self.send_changed.notify_all();
        Ok(())
    }
}
