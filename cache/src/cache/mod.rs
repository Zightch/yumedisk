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
use crate::MAX_FLUSH_MERGE_TTL;
use crate::MAX_READAHEAD_BYTES;
use crate::deps::CacheDeps;
use crate::flush::FlushPolicy;
use crate::resident::{LoadState, TwoQueueResident};
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{
    CacheSnapshot, HeavyIoStatsSnapshot, HookPoint, TestHooks, WaitStatsSnapshot,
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
        if config.flush_pending_limit_bytes == 0 {
            return Err(CacheError::InvalidConfig(
                "flush_pending_limit_bytes must be greater than 0",
            ));
        }
        if config.flush_batch_max_bytes == 0 {
            return Err(CacheError::InvalidConfig(
                "flush_batch_max_bytes must be greater than 0",
            ));
        }

        let layout = TouchedLayout::new(config.block_size_bytes)?;
        let state = Arc::new(Mutex::new(CacheRuntimeState::new(TwoQueueResident::new(
            config.fifo_capacity_blocks,
            config.lru_capacity_blocks,
            layout.block_size_usize()?,
        )?)));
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
        if config.flush_merge_ttl < MIN_DIRTY_SCAN_INTERVAL {
            config.flush_merge_ttl = MIN_DIRTY_SCAN_INTERVAL;
        }
        if config.flush_merge_ttl > MAX_FLUSH_MERGE_TTL {
            config.flush_merge_ttl = MAX_FLUSH_MERGE_TTL;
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

        // 多块读整段下发；不适用时退回逐块路径。
        if self.read_span_touched_blocks(&touched_blocks, buffer, block_size)? {
            self.note_read_end(end);
            return Ok(());
        }

        let read_len = self.readahead_len(offset, buffer.len(), &touched_blocks, block_size);

        for (index, touched) in touched_blocks.iter().enumerate() {
            let block_read_len = if index == 0 { read_len } else { block_size };
            self.read_touched_block(touched, buffer, block_size, block_read_len)?;
        }

        self.note_read_end(end);
        Ok(())
    }

    /// 把「缺失块所在的整段」一次性读回来。
    ///
    /// 适用条件：请求覆盖的块里至少有两个在 resident 和 flush 都缺失，且没有块处于
    /// `LoadingRemote`。取最低缺失块的起点到最高缺失块的终点（本身就是 4 KiB 对齐），
    /// 整段交给 `AtIo`，由 `DiskSession` 按 64 KiB 拆帧；数据回来后按块装 resident，
    /// 再按 touched 区间回填调用方 buffer。
    ///
    /// 中间被 flush 覆盖的块也在整段里（会多读几 KiB），但落地时用 flush overlay
    /// 覆盖，绝不用远端字节。
    ///
    /// 返回 `Ok(false)` 表示这次请求不适用，调用方走逐块路径。
    fn read_span_touched_blocks(
        &self,
        touched_blocks: &[TouchedBlock],
        buffer: &mut [u8],
        block_size: usize,
    ) -> Result<bool, CacheError> {
        if touched_blocks.len() < 2 {
            return Ok(false);
        }
        let block_size_u64 = block_size as u64;

        let span = {
            let state = self.state.lock().unwrap();
            state.ensure_running()?;
            let mut span: Option<(u64, u64)> = None;
            for touched in touched_blocks {
                match state
                    .resident
                    .get(touched.block_index)
                    .map(|entry| entry.state.load_state)
                {
                    // 有块正在远端加载：交给逐块路径去等待。
                    Some(LoadState::LoadingRemote) => return Ok(false),
                    Some(LoadState::Ready) => continue,
                    None => {}
                }
                if state.flush.block_has_data(touched.block_base, block_size) {
                    continue;
                }
                span = Some(match span {
                    None => (touched.block_base, touched.block_base + block_size_u64),
                    Some((start, _)) => (start, touched.block_base + block_size_u64),
                });
            }
            match span {
                Some((start, end)) if end - start > block_size_u64 => (start, end),
                _ => return Ok(false),
            }
        };

        let span_len = usize::try_from(span.1 - span.0)
            .map_err(|_| CacheError::ArithmeticOverflow("read span length"))?;
        let mut data = vec![0u8; span_len];
        Self::execute_right_read(
            &self.heavy_io_gate,
            self.right.as_ref(),
            span.0,
            &mut data,
            #[cfg(any(test, feature = "test-hooks"))]
            self.deps.hooks(),
            #[cfg(any(test, feature = "test-hooks"))]
            self.deps.heavy_io(),
            #[cfg(any(test, feature = "test-hooks"))]
            crate::test_support::HeavyIoStage::Foreground,
        )?;

        let mut outside = Vec::new();
        {
            let mut state = self.state.lock().unwrap();
            state.ensure_running()?;
            for touched in touched_blocks {
                let base = touched.block_base;
                if base < span.0 || base >= span.1 {
                    outside.push(touched.clone());
                    continue;
                }
                let offset = usize::try_from(base - span.0)
                    .map_err(|_| CacheError::ArithmeticOverflow("read span offset"))?;
                let block = &data[offset..offset + block_size];

                match state
                    .resident
                    .get(touched.block_index)
                    .map(|entry| entry.state.load_state)
                {
                    Some(LoadState::Ready) => {
                        Self::copy_ready_block(&state, touched, buffer)?;
                    }
                    Some(LoadState::LoadingRemote) => {
                        // 入口已经排除，这里只做防御。
                        outside.push(touched.clone());
                    }
                    None => {
                        if state.flush.block_has_data(base, block_size) {
                            // flush 覆盖的字节在远端是旧值，改成 overlay 之后的视图。
                            let mut view = block.to_vec();
                            state.flush.overlay_block(base, &mut view)?;
                            buffer[touched.buffer_range()]
                                .copy_from_slice(&view[touched.block_range()]);
                        } else {
                            // 安装是 best-effort：FIFO 满就只返回、不缓存。
                            let _ = state.resident.try_insert_ready(
                                touched.block_index,
                                block.to_vec(),
                                block_size,
                            )?;
                            buffer[touched.buffer_range()]
                                .copy_from_slice(&block[touched.block_range()]);
                        }
                    }
                }
            }
        }
        self.notify_runtime_waiters();

        for touched in &outside {
            self.read_touched_block(touched, buffer, block_size, block_size)?;
        }
        Ok(true)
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
                let _state = self.submit_flush_ranges(
                    state,
                    &[(offset, data.to_vec())],
                    FlushPolicy::Immediate,
                )?;
                return Ok(());
            }
        }

        let touched_blocks = self.layout.touched_blocks(offset, data.len())?;
        for touched in touched_blocks {
            self.write_touched_block(&touched, data)?;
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
            self.config.flush_pending_limit_bytes,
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
            if let Some(entry) = state.resident.get(block_index)
                && (entry.state.load_state != crate::resident::LoadState::Ready
                    || !entry.state.dirty_ranges.is_empty()
                    || !entry.state.pending_patches.is_empty())
            {
                return Ok(false);
            }
        }
        Ok(true)
    }

    /// large write 旁路只在请求范围不覆盖任何 resident 块时成立。
    fn range_covers_left_blocks(
        state: &CacheRuntimeState,
        offset: u64,
        length: usize,
        layout: &TouchedLayout,
    ) -> Result<bool, CacheError> {
        for touched in layout.touched_blocks(offset, length)? {
            if state.resident.get(touched.block_index).is_some() {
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
            CacheSnapshot {
                resident: state.resident.debug_snapshot(),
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
