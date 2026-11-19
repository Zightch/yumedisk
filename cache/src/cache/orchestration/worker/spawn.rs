use std::sync::{Arc, Condvar, Mutex};
use std::thread::{self, JoinHandle};

use super::super::JobRuntime;
use crate::AtIo;
use crate::CacheConfig;
use crate::cache::Cache;
use crate::cache::heavy_io_gate::{DEFAULT_GLOBAL_HEAVY_IO_PARALLELISM, HeavyIoGate};
use crate::cache::state::CacheRuntimeState;
use crate::temp::TempStore;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{HeavyIoRecorder, TempConcurrencyRecorder, TestHooks};
use crate::touched::TouchedLayout;

impl<R: AtIo + 'static> Cache<R> {
    pub(in crate::cache) fn spawn_workers(
        config: CacheConfig,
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
    ) -> Vec<JoinHandle<()>> {
        let mut workers = Vec::with_capacity(
            1 + DEFAULT_GLOBAL_HEAVY_IO_PARALLELISM + config.temp_io_parallelism,
        );

        {
            let config = config.clone();
            let layout = layout.clone();
            let state = Arc::clone(&state);
            let state_changed = Arc::clone(&state_changed);
            let block_local_changed = Arc::clone(&block_local_changed);
            let resident_admission_changed = Arc::clone(&resident_admission_changed);
            let producer_changed = Arc::clone(&producer_changed);
            let jobs = Arc::clone(&jobs);
            #[cfg(any(test, feature = "test-hooks"))]
            let temp_concurrency = temp_concurrency.clone();
            workers.push(
                thread::Builder::new()
                    .name("cache-scheduler-worker".to_string())
                    .spawn(move || {
                        Self::run_scheduler_worker(
                            config,
                            layout,
                            state,
                            state_changed,
                            block_local_changed,
                            resident_admission_changed,
                            producer_changed,
                            jobs,
                            #[cfg(any(test, feature = "test-hooks"))]
                            temp_concurrency,
                        );
                    })
                    .expect("cache scheduler worker thread must start"),
            );
        }

        for worker_index in 0..DEFAULT_GLOBAL_HEAVY_IO_PARALLELISM {
            let layout = layout.clone();
            let state = Arc::clone(&state);
            let state_changed = Arc::clone(&state_changed);
            let block_local_changed = Arc::clone(&block_local_changed);
            let resident_admission_changed = Arc::clone(&resident_admission_changed);
            let temp_budget_changed = Arc::clone(&temp_budget_changed);
            let producer_changed = Arc::clone(&producer_changed);
            let jobs = Arc::clone(&jobs);
            let heavy_io_gate = Arc::clone(&heavy_io_gate);
            let temp = temp.clone();
            let right = Arc::clone(&right);
            #[cfg(any(test, feature = "test-hooks"))]
            let hooks = hooks.clone();
            #[cfg(any(test, feature = "test-hooks"))]
            let temp_concurrency = temp_concurrency.clone();
            #[cfg(any(test, feature = "test-hooks"))]
            let heavy_io = heavy_io.clone();
            workers.push(
                thread::Builder::new()
                    .name(format!("cache-executor-worker-{worker_index}"))
                    .spawn(move || {
                        Self::run_executor_worker(
                            layout,
                            state,
                            state_changed,
                            block_local_changed,
                            resident_admission_changed,
                            temp_budget_changed,
                            producer_changed,
                            jobs,
                            heavy_io_gate,
                            temp,
                            right,
                            #[cfg(any(test, feature = "test-hooks"))]
                            hooks,
                            #[cfg(any(test, feature = "test-hooks"))]
                            temp_concurrency,
                            #[cfg(any(test, feature = "test-hooks"))]
                            heavy_io,
                        );
                    })
                    .expect("cache executor worker thread must start"),
            );
        }

        for worker_index in 0..config.temp_io_parallelism {
            let layout = layout.clone();
            let state = Arc::clone(&state);
            let state_changed = Arc::clone(&state_changed);
            let block_local_changed = Arc::clone(&block_local_changed);
            let resident_admission_changed = Arc::clone(&resident_admission_changed);
            let temp_budget_changed = Arc::clone(&temp_budget_changed);
            let producer_changed = Arc::clone(&producer_changed);
            let jobs = Arc::clone(&jobs);
            let heavy_io_gate = Arc::clone(&heavy_io_gate);
            let temp = temp.clone();
            let right = Arc::clone(&right);
            #[cfg(any(test, feature = "test-hooks"))]
            let hooks = hooks.clone();
            #[cfg(any(test, feature = "test-hooks"))]
            let temp_concurrency = temp_concurrency.clone();
            #[cfg(any(test, feature = "test-hooks"))]
            let heavy_io = heavy_io.clone();
            workers.push(
                thread::Builder::new()
                    .name(format!("cache-send-worker-{worker_index}"))
                    .spawn(move || {
                        Self::run_send_worker(
                            layout,
                            state,
                            state_changed,
                            block_local_changed,
                            resident_admission_changed,
                            temp_budget_changed,
                            producer_changed,
                            jobs,
                            heavy_io_gate,
                            temp,
                            right,
                            #[cfg(any(test, feature = "test-hooks"))]
                            hooks,
                            #[cfg(any(test, feature = "test-hooks"))]
                            temp_concurrency,
                            #[cfg(any(test, feature = "test-hooks"))]
                            heavy_io,
                        );
                    })
                    .expect("cache send worker thread must start"),
            );
        }

        workers
    }
}
