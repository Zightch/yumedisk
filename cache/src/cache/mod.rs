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
    /// 连续预取次数；窗口按 4 KiB -> 16 KiB -> 32 KiB 爬坡。
    readahead_run: AtomicU64,
    /// 上一次预取覆盖到的结束偏移；只有新预取正好接在这里才继续爬坡。
    readahead_frontier: AtomicU64,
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
        let heavy_io_gate = Arc::new(HeavyIoGate::new(config.flush_io_parallelism.max(1)));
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
            readahead_run: AtomicU64::new(0),
            readahead_frontier: AtomicU64::new(NO_READ_END),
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
            return Ok(());
        }

        let touched_blocks = self.layout.touched_blocks(offset, buffer.len())?;
        let block_size = self.layout.block_size_usize()?;

        // 多块读整段下发；不适用时退回逐块路径。
        if self.read_span_touched_blocks(&touched_blocks, buffer, block_size)? {
            return Ok(());
        }

        for touched in touched_blocks.iter() {
            self.read_touched_block(touched, buffer, block_size)?;
        }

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

        let (span, start_epoch) = {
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
            let span = match span {
                Some((start, end)) if end - start > block_size_u64 => (start, end),
                _ => return Ok(false),
            };
            // 记录远端读发起前的本地变更纪元；落地前比对。
            (span, state.mutation_epoch())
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
            // 远端读发起后，覆盖块可能在读取期间被本地写提交或写回完成；
            // 这时整段远端数据里对应块的字节已经过期，不能当干净块安装，
            // 也不能拿它的缺口字节补 flush overlay。保守起见交给逐块路径重新裁决。
            let remote_still_fresh = state.mutation_epoch() == start_epoch;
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
                        if !remote_still_fresh {
                            outside.push(touched.clone());
                        } else if state.flush.block_has_data(base, block_size) {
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
            self.read_touched_block(touched, buffer, block_size)?;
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
            let mut submitted = false;
            {
                let mut state = self.state.lock().unwrap();
                state.ensure_running()?;
                loop {
                    if Self::range_covers_left_blocks(&state, offset, data.len(), &self.layout)? {
                        // 覆盖范围里已经有 resident 块（含正在远端加载的块）：
                        // 交给逐块路径，由 plan 决定 patch 还是等待。
                        break;
                    }
                    let ranges = [(offset, data.to_vec())];
                    state = Self::wait_for_flush_submission(
                        &self.state_changed,
                        &self.producer_changed,
                        self.config.flush_pending_limit_bytes,
                        state,
                        &ranges,
                    )?;
                    if Self::range_covers_left_blocks(&state, offset, data.len(), &self.layout)? {
                        // 等待期间读线程把覆盖块装进了 resident：重新裁决。
                        continue;
                    }
                    Self::submit_flush_ranges_locked(&mut state, &ranges, FlushPolicy::Immediate);
                    self.producer_changed.notify_one();
                    submitted = true;
                    break;
                }
            }
            if submitted {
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

    /// 计算这次远端预取要拉多长。
    ///
    /// 只有「这次远端读正好接在上一次预取覆盖的末尾」才算连续访问。窗口按
    /// `block, 4x, configured` 跳两档，最多到 `readahead_bytes`：
    ///
    /// | 连续次数 | 1 | 2 | 3+ |
    /// | --- | --- | --- | --- |
    /// | 窗口 | block | 4x | 上限 |
    ///
    /// 也就是第一次检测到连续就直接放大到 4 倍，第三次起用满窗。
    ///
    /// 任何一次不连续的远端读都会把爬坡清零，回到「请求多少读多少」。命中不经过
    /// 这里，所以窗口内部的读不会打断链条。
    fn readahead_window(&self, block_base: u64, block_size: usize) -> usize {
        let configured = self.config.readahead_bytes as usize;
        if configured == 0 || configured <= block_size {
            return block_size;
        }

        let run = if self.readahead_frontier.load(Ordering::Acquire) == block_base {
            self.readahead_run.fetch_add(1, Ordering::AcqRel) + 1
        } else {
            self.readahead_run.store(1, Ordering::Release);
            1
        };
        // 第一次只要当前块；第一次连续就放大到 4 倍，之后直接用满窗。
        let window = match run {
            1 => block_size,
            2 => block_size.saturating_mul(4).min(configured),
            _ => configured,
        };
        self.readahead_frontier
            .store(block_base + window as u64, Ordering::Release);
        window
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
                    || !entry.state.dirty_ranges.is_empty())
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
