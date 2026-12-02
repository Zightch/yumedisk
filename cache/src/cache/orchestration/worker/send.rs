use std::sync::{Arc, Condvar, Mutex};

use super::super::{JobRuntime, WorkerJob};
use crate::AtIo;
use crate::cache::Cache;
use crate::cache::heavy_io_gate::HeavyIoGate;
use crate::cache::state::CacheRuntimeState;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{HeavyIoRecorder, HeavyIoStage, TestHooks};

impl<R: AtIo + 'static> Cache<R> {
    pub(super) fn run_send_worker(
        state: Arc<Mutex<CacheRuntimeState>>,
        state_changed: Arc<Condvar>,
        block_local_changed: Arc<Condvar>,
        resident_admission_changed: Arc<Condvar>,
        producer_changed: Arc<Condvar>,
        jobs: Arc<JobRuntime>,
        heavy_io_gate: Arc<HeavyIoGate>,
        right: Arc<R>,
        #[cfg(any(test, feature = "test-hooks"))] hooks: TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: HeavyIoRecorder,
    ) {
        loop {
            let Some(job) = jobs.pop_send_wait() else {
                return;
            };
            let WorkerJob::FlushRange { range } = job else {
                panic!("send worker must only receive flush job");
            };

            let start = range.start;
            let len = range.len();
            let write_result = Self::execute_right_write(
                heavy_io_gate.as_ref(),
                right.as_ref(),
                start,
                &range.data,
                #[cfg(any(test, feature = "test-hooks"))]
                &hooks,
                #[cfg(any(test, feature = "test-hooks"))]
                &heavy_io,
                #[cfg(any(test, feature = "test-hooks"))]
                HeavyIoStage::Worker,
            );

            let mut state_guard = state.lock().unwrap();
            if write_result.is_ok() {
                state_guard.flush.ack(start, len);
            } else {
                // 失败保留数据，退回 pending 等下一轮重试。
                state_guard.flush.requeue(start, len);
            }
            drop(state_guard);
            Self::notify_runtime_condvars(
                &state_changed,
                &block_local_changed,
                &resident_admission_changed,
            );
            producer_changed.notify_one();
        }
    }
}
