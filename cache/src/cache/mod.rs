mod diagnostics;
mod execution;
pub(crate) mod heavy_io_gate;
mod lifecycle;
mod orchestration;
mod state;
#[cfg(test)]
mod tests;

pub use self::diagnostics::CacheDiagnosticHandle;

use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::thread::JoinHandle;
use std::time::Duration;

use self::heavy_io_gate::HeavyIoGate;
use self::orchestration::JobRuntime;
use self::state::CacheRuntimeState;
use crate::CacheActivitySnapshot;
use crate::MAX_READAHEAD_BYTES;
use crate::deps::CacheDeps;
use crate::resident::TwoQueueResident;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{
    CacheSnapshot, HeavyIoStatsSnapshot, HookPoint, PreWriteSnapshot as DebugPreWriteSnapshot,
    TestHooks, WaitStatsSnapshot,
};
use crate::touched::{TouchedBlock, TouchedLayout};
use crate::{AtIo, CacheConfig, CacheError};

pub(crate) const MIN_DIRTY_SCAN_INTERVAL: Duration = Duration::from_millis(100);
const NO_READ_END: u64 = u64::MAX;

#[derive(Debug)]
pub struct Cache<R> {
    config: CacheConfig,
    layout: TouchedLayout,
    state: Arc<Mutex<CacheRuntimeState>>,
    state_changed: Arc<Condvar>,
    block_local_changed: Arc<Condvar>,
    resident_admission_changed: Arc<Condvar>,
    producer_changed: Arc<Condvar>,
    jobs: Arc<JobRuntime>,
    heavy_io_gate: Arc<HeavyIoGate>,
    /// 上一次成功读请求的结束偏移；连续读据此触发 readahead。
    last_read_end: Arc<AtomicU64>,
    #[cfg(any(test, feature = "test-hooks"))]
    deps: CacheDeps,
    right: Arc<R>,
    workers: Mutex<Vec<JoinHandle<()>>>,
}

impl<R: AtIo + 'static> Cache<R> {
    pub fn new(config: CacheConfig, right: R) -> Result<Self, CacheError> {
        let deps = CacheDeps::new();
        Self::build(config, right, deps)
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn new_for_test(
        config: CacheConfig,
        right: R,
        hooks: TestHooks,
    ) -> Result<Self, CacheError> {
        let deps = CacheDeps::new().with_test_hooks(hooks);
        Self::build(config, right, deps)
    }

    fn build(config: CacheConfig, right: R, deps: CacheDeps) -> Result<Self, CacheError> {
        #[cfg(not(any(test, feature = "test-hooks")))]
        let _ = deps;
        let config = Self::normalize_config(config);
        if config.flush_io_parallelism == 0 {
            return Err(CacheError::InvalidConfig(
                "flush_io_parallelism must be greater than 0",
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
        let producer_changed = Arc::new(Condvar::new());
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
            Arc::clone(&producer_changed),
            Arc::clone(&jobs),
            Arc::clone(&heavy_io_gate),
            Arc::clone(&right),
            #[cfg(any(test, feature = "test-hooks"))]
            deps.hooks().clone(),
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
            producer_changed,
            jobs,
            heavy_io_gate,
            last_read_end: Arc::new(AtomicU64::new(NO_READ_END)),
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
        if config.readahead_bytes > 0 {
            config.readahead_bytes = config
                .readahead_bytes
                .max(config.block_size_bytes)
                .min(MAX_READAHEAD_BYTES);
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
        if buffer.is_empty() {
            return Ok(());
        }
        let end = offset
            .checked_add(buffer.len() as u64)
            .ok_or(CacheError::InvalidRange {
                offset,
                length: buffer.len(),
            })?;

        if self.should_bypass_read(offset, end, buffer.len())? {
            Self::execute_right_read(
                &self.heavy_io_gate,
                self.right.as_ref(),
                offset,
                buffer,
                #[cfg(any(test, feature = "test-hooks"))]
                self.deps.hooks(),
                #[cfg(any(test, feature = "test-hooks"))]
                self.deps.heavy_io(),
                #[cfg(any(test, feature = "test-hooks"))]
                crate::test_support::HeavyIoStage::Foreground,
            )?;
            self.note_read_end(end);
            return Ok(());
        }

        let touched_blocks = self.layout.touched_blocks(offset, buffer.len())?;
        let block_size = self.layout.block_size_usize()?;
        let read_len = self.readahead_len(offset, buffer.len(), &touched_blocks, block_size);

        for (index, touched) in touched_blocks.iter().enumerate() {
            let block_read_len = if index == 0 { read_len } else { block_size };
            self.read_touched_block(touched, buffer, block_size, block_read_len)?;
        }

        self.note_read_end(end);
        Ok(())
    }

    pub fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), CacheError> {
        if data.is_empty() {
            return Ok(());
        }
        offset
            .checked_add(data.len() as u64)
            .ok_or(CacheError::InvalidRange {
                offset,
                length: data.len(),
            })?;

        if self.config.large_write_bypass_bytes > 0
            && data.len() >= self.config.large_write_bypass_bytes as usize
        {
            let state = self.state.lock().unwrap();
            state.ensure_running()?;
            if !Self::range_covers_left_blocks(&state, offset, data.len(), &self.layout)? {
                let _state = self.submit_flush_ranges(state, &[(offset, data.to_vec())])?;
                return Ok(());
            }
        }

        let touched_blocks = self.layout.touched_blocks(offset, data.len())?;
        let block_size = self.layout.block_size_usize()?;
        for touched in touched_blocks {
            self.write_touched_block(&touched, data, block_size)?;
        }
        Ok(())
    }

    pub fn activity_snapshot(&self) -> CacheActivitySnapshot {
        let block_size = self.layout.block_size_u64();
        let state = self.state.lock().unwrap();
        state.activity_snapshot(block_size)
    }

    pub fn diagnostic_handle(&self) -> CacheDiagnosticHandle {
        CacheDiagnosticHandle::new(
            Arc::downgrade(&self.state),
            Arc::downgrade(&self.jobs),
            Arc::downgrade(&self.heavy_io_gate),
            self.layout.block_size_u64(),
        )
    }

    fn note_read_end(&self, end: u64) {
        self.last_read_end.store(end, Ordering::Release);
    }

    fn readahead_len(
        &self,
        offset: u64,
        length: usize,
        touched: &[TouchedBlock],
        block_size: usize,
    ) -> usize {
        let configured = self.config.readahead_bytes as usize;
        if configured == 0
            || length > block_size
            || touched.len() != 1
            || offset != touched[0].block_base
        {
            return block_size;
        }
        if self.last_read_end.load(Ordering::Acquire) != offset {
            return block_size;
        }
        configured
    }

    fn should_bypass_read(&self, offset: u64, end: u64, length: usize) -> Result<bool, CacheError> {
        let threshold = self.config.large_read_bypass_bytes;
        if threshold == 0 || length < threshold as usize {
            return Ok(false);
        }

        let state = self.state.lock().unwrap();
        state.ensure_running()?;
        if state.flush.has_overlap(offset, end) {
            return Ok(false);
        }
        for touched in self.layout.touched_blocks(offset, length)? {
            let block_index = touched.block_index;
            if let Some(entry) = state.resident.get(block_index) {
                if entry.state.load_state != crate::resident::LoadState::Ready
                    || !entry.state.dirty_ranges.is_empty()
                    || !entry.state.pending_patches.is_empty()
                {
                    return Ok(false);
                }
            }
            if state.pre_write.lookup(block_index).is_some() {
                return Ok(false);
            }
        }
        Ok(true)
    }

    /// large write 旁路只在请求范围不覆盖任何 resident / pre_write 块时成立。
    fn range_covers_left_blocks(
        state: &CacheRuntimeState,
        offset: u64,
        length: usize,
        layout: &TouchedLayout,
    ) -> Result<bool, CacheError> {
        for touched in layout.touched_blocks(offset, length)? {
            let block_index = touched.block_index;
            if state.resident.get(block_index).is_some()
                || state.pre_write.lookup(block_index).is_some()
            {
                return Ok(true);
            }
        }
        Ok(false)
    }

    pub(crate) fn notify_runtime_waiters(&self) {
        self.state_changed.notify_all();
        self.block_local_changed.notify_all();
        self.resident_admission_changed.notify_all();
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn debug_snapshot(&self) -> CacheSnapshot {
        let snapshot = {
            let state = self.state.lock().unwrap();
            let resident = state.resident.debug_snapshot();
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
                flush_ranges: state.flush.debug_ranges(),
                force_flush_requested: state.force_flush_requested,
                stop_requested: state.stop_requested,
            }
        };
        self.deps
            .hooks()
            .observe_state(HookPoint::DebugSnapshot, &snapshot);
        snapshot
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn wait_stats_snapshot(&self) -> WaitStatsSnapshot {
        self.deps.waits().snapshot()
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn heavy_io_stats_snapshot(&self) -> HeavyIoStatsSnapshot {
        self.deps.heavy_io().snapshot()
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn reset_heavy_io_stats(&self) {
        self.deps.heavy_io().reset();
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
        Ok(())
    }
}
