use std::sync::{Arc, Condvar, Mutex};
use std::time::Instant;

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
            // pending 里保存分段，真正写远端前才展平一次，避免合并时平方级复制。
            let data = range.flatten();
            let write_result = Self::execute_right_write(
                heavy_io_gate.as_ref(),
                right.as_ref(),
                start,
                &data,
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
                // 失败保留数据，退回 pending 并按失败次数退避，避免快速失败空转。
                state_guard.flush.requeue(start, len, Instant::now());
            }
            // ack/requeue 都改变了 flush 对这段字节的权威性；让并发远端读
            // 在安装前重新裁决，避免把写前读到的旧字节当干净块落地。
            state_guard.note_remote_mutation();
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
