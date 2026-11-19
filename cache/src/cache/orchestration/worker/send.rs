use std::sync::{Arc, Condvar, Mutex};

use super::super::transitions;
use super::super::{JobRuntime, WorkerJob};
use crate::AtIo;
use crate::CacheError;
use crate::cache::Cache;
use crate::cache::heavy_io_gate::HeavyIoGate;
use crate::cache::state::CacheRuntimeState;
use crate::temp::TempStore;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{
    HeavyIoRecorder, HeavyIoStage, HookPoint, TempConcurrencyRecorder, TestHooks,
};
use crate::touched::TouchedLayout;

impl<R: AtIo + 'static> Cache<R> {
    pub(super) fn run_send_worker(
        layout: TouchedLayout,
        state: Arc<Mutex<CacheRuntimeState>>,
        state_changed: Arc<Condvar>,
        block_local_changed: Arc<Condvar>,
        resident_admission_changed: Arc<Condvar>,
        temp_budget_changed: Arc<Condvar>,
        producer_changed: Arc<Condvar>,
        jobs: Arc<JobRuntime>,
        heavy_io_gate: Arc<HeavyIoGate>,
        temp: TempStore,
        right: Arc<R>,
        #[cfg(any(test, feature = "test-hooks"))] hooks: TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: TempConcurrencyRecorder,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: HeavyIoRecorder,
    ) {
        loop {
            let Some(job) = jobs.pop_send_wait() else {
                return;
            };
            match job {
                WorkerJob::FlushTempToRight {
                    block_index,
                    block_base,
                } => {
                    let _ = Self::flush_active_temp(
                        &layout,
                        &state,
                        &state_changed,
                        &block_local_changed,
                        &resident_admission_changed,
                        &temp_budget_changed,
                        &producer_changed,
                        &heavy_io_gate,
                        &temp,
                        right.as_ref(),
                        block_index,
                        block_base,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &hooks,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &temp_concurrency,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &heavy_io,
                    );
                }
                _ => panic!("send worker must only receive flush job"),
            }
        }
    }

    fn flush_active_temp(
        layout: &TouchedLayout,
        state: &Arc<Mutex<CacheRuntimeState>>,
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
        temp_budget_changed: &Arc<Condvar>,
        producer_changed: &Arc<Condvar>,
        heavy_io_gate: &Arc<HeavyIoGate>,
        temp: &TempStore,
        right: &R,
        block_index: u64,
        block_base: u64,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<(), CacheError> {
        let mut temp_buffer = vec![0u8; layout.block_size_usize()?];
        let read_result = Self::execute_temp_read(
            heavy_io_gate.as_ref(),
            temp,
            block_index,
            &mut temp_buffer,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
            #[cfg(any(test, feature = "test-hooks"))]
            HeavyIoStage::Worker,
        );
        if read_result.is_err() {
            let _ = Self::execute_temp_delete(
                heavy_io_gate.as_ref(),
                temp,
                block_index,
                #[cfg(any(test, feature = "test-hooks"))]
                heavy_io,
                #[cfg(any(test, feature = "test-hooks"))]
                HeavyIoStage::Worker,
            );

            let mut state_guard = state.lock().unwrap();
            transitions::finish_temp_flush_read_failure(
                &mut state_guard,
                block_index,
                #[cfg(any(test, feature = "test-hooks"))]
                temp_concurrency,
            )?;

            drop(state_guard);
            Self::notify_runtime_condvars(
                state_changed,
                block_local_changed,
                resident_admission_changed,
            );
            temp_budget_changed.notify_one();
            producer_changed.notify_one();
            return Ok(());
        }

        let flush_result = layout
            .validate_right_io(block_base, temp_buffer.len())
            .and_then(|_| {
                Self::execute_right_write(
                    heavy_io_gate.as_ref(),
                    right,
                    block_base,
                    &temp_buffer,
                    #[cfg(any(test, feature = "test-hooks"))]
                    hooks,
                    #[cfg(any(test, feature = "test-hooks"))]
                    heavy_io,
                    #[cfg(any(test, feature = "test-hooks"))]
                    HeavyIoStage::Worker,
                )
            });

        let mut state_guard = state.lock().unwrap();
        transitions::finish_temp_flush_write(
            &mut state_guard,
            block_index,
            flush_result.is_ok(),
            #[cfg(any(test, feature = "test-hooks"))]
            temp_concurrency,
        )?;

        drop(state_guard);
        #[cfg(any(test, feature = "test-hooks"))]
        hooks.reach_gate(HookPoint::AfterTempRightWriteAckBeforeRetire);
        Self::notify_runtime_condvars(
            state_changed,
            block_local_changed,
            resident_admission_changed,
        );
        temp_budget_changed.notify_one();
        producer_changed.notify_one();
        Ok(())
    }
}
