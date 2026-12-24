mod diagnostics;
mod execution;
mod heavy_io_gate;
mod jobs;
mod lifecycle;
mod read;
mod state;
#[cfg(test)]
mod tests;
mod wait;
mod worker;
mod write;

pub use self::diagnostics::CacheDiagnosticHandle;

use std::sync::{Arc, Condvar, Mutex};
use std::thread::JoinHandle;
use std::time::Duration;

use self::heavy_io_gate::HeavyIoGate;
use self::jobs::JobRuntime;
use self::state::CacheRuntimeState;
use crate::resident::TwoQueueResident;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{
    CacheSnapshot, HeavyIoStatsSnapshot, HookPoint, TestHooks, WaitStatsSnapshot,
};
use crate::touched::TouchedLayout;
use crate::{AtIo, CacheConfig, CacheError, CacheFault};

/// 字节范围写回缓存。Drop 停止并回收线程，不保证刷空，请显式 flush_and_wait。
#[derive(Debug)]
pub struct Cache<R> {
    runtime: Arc<Runtime<R>>,
    workers: Vec<JoinHandle<()>>,
}

#[derive(Debug)]
struct Runtime<R> {
    config: CacheConfig,
    layout: TouchedLayout,
    state: Mutex<CacheRuntimeState>,
    state_changed: Condvar,
    resident_changed: Condvar,
    producer_changed: Condvar,
    jobs: JobRuntime,
    heavy_io_gate: HeavyIoGate,
    #[cfg(any(test, feature = "test-hooks"))]
    hooks: TestHooks,
    #[cfg(any(test, feature = "test-hooks"))]
    waits: crate::test_support::WaitRecorder,
    #[cfg(any(test, feature = "test-hooks"))]
    heavy_io: crate::test_support::HeavyIoRecorder,
    right: R,
}

impl<R: AtIo + 'static> Cache<R> {
    pub fn new(config: CacheConfig, right: R) -> Result<Self, CacheError> {
        Self::build(
            config,
            right,
            #[cfg(any(test, feature = "test-hooks"))]
            TestHooks::default(),
        )
    }

    fn build(
        config: CacheConfig,
        right: R,
        #[cfg(any(test, feature = "test-hooks"))] hooks: TestHooks,
    ) -> Result<Self, CacheError> {
        let config = config.normalized()?;
        let layout = TouchedLayout::new(config.block_size_bytes);
        let resident = TwoQueueResident::new(
            config.fifo_capacity_blocks,
            config.lru_capacity_blocks,
            layout.block_size_usize(),
        );
        let runtime = Arc::new(Runtime {
            config,
            layout,
            right,
            state: Mutex::new(CacheRuntimeState::new(resident)),
            state_changed: Condvar::new(),
            resident_changed: Condvar::new(),
            producer_changed: Condvar::new(),
            jobs: JobRuntime::default(),
            heavy_io_gate: HeavyIoGate::default(),
            #[cfg(any(test, feature = "test-hooks"))]
            hooks,
            #[cfg(any(test, feature = "test-hooks"))]
            waits: Default::default(),
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io: Default::default(),
        });
        let workers = runtime
            .spawn_workers()
            .map_err(|err| CacheFault::WorkerStart(err.to_string()))?;
        Ok(Self { runtime, workers })
    }

    pub fn config(&self) -> &CacheConfig {
        &self.runtime.config
    }

    pub fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), CacheError> {
        self.runtime.read_at(offset, buffer)
    }

    /// 成功仅表示本地已接受，不代表后端已确认。
    pub fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), CacheError> {
        self.runtime.write_at(offset, data)
    }

    pub fn has_dirty_data(&self) -> bool {
        self.runtime.state.lock().unwrap().has_dirty_data()
    }

    /// 强制推进写回，等待缓存静稳。调用方负责停止新写；超时不取消后台写回。
    pub fn flush_and_wait(&self, timeout: Duration) -> Result<(), CacheError> {
        self.runtime.flush_and_wait(timeout)
    }

    pub fn diagnostic_handle(&self) -> CacheDiagnosticHandle {
        CacheDiagnosticHandle::new(self.runtime.clone())
    }
}

#[cfg(any(test, feature = "test-hooks"))]
impl<R: AtIo + 'static> Cache<R> {
    pub fn new_for_test(
        config: CacheConfig,
        right: R,
        hooks: TestHooks,
    ) -> Result<Self, CacheError> {
        Self::build(config, right, hooks)
    }

    pub(crate) fn right(&self) -> &R {
        &self.runtime.right
    }

    pub fn debug_snapshot(&self) -> CacheSnapshot {
        let snapshot = {
            let state = self.runtime.state.lock().unwrap();
            CacheSnapshot {
                resident: state.resident.debug_snapshot(),
                flush_ranges: state.flush.debug_ranges(),
                force_flush_requested: state.force_flush_requested,
                stop_requested: state.stop_requested,
            }
        };
        self.runtime
            .hooks
            .observe_state(HookPoint::DebugSnapshot, &snapshot);
        snapshot
    }

    pub fn wait_stats_snapshot(&self) -> WaitStatsSnapshot {
        self.runtime.waits.snapshot()
    }

    pub fn heavy_io_stats_snapshot(&self) -> HeavyIoStatsSnapshot {
        self.runtime.heavy_io.snapshot()
    }

    pub fn reset_heavy_io_stats(&self) {
        self.runtime.heavy_io.reset();
    }

    #[cfg(test)]
    pub(crate) fn patch_resident_for_test(
        &self,
        block_index: u64,
        range: std::ops::Range<usize>,
        data: &[u8],
    ) -> Result<(), CacheError> {
        let mut state = self.runtime.state.lock().unwrap();
        state.resident.patch_ready_block(block_index, range, data)?;
        drop(state);
        self.runtime.notify_waiters();
        self.runtime.producer_changed.notify_one();
        Ok(())
    }
}
