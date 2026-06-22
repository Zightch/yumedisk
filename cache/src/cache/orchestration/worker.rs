use std::sync::mpsc::SyncSender;
use std::sync::{Arc, Condvar, Mutex};
use std::thread::{self, JoinHandle};
use std::time::Instant;

use super::super::Cache;
use super::super::heavy_io_gate::{DEFAULT_GLOBAL_HEAVY_IO_PARALLELISM, HeavyIoGate};
use super::super::state::{
    CacheRuntimeState, QueuedPreWriteDrain, QueuedTempWrite, SnapshotTempWriteMode, WorkerAction,
};
#[cfg(test)]
use super::super::state::TempOpKind;
use super::transitions;
use super::{JobRuntime, WorkerJob};
use crate::pre_write::PreWriteDrainCause;
use crate::temp::TempStore;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{
    HeavyIoRecorder, HeavyIoStage, HookPoint, TempConcurrencyRecorder, TestHooks,
};
use crate::touched::TouchedLayout;
use crate::{AtIo, CacheConfig, CacheError};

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
        send_changed: Arc<Condvar>,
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
            let temp_budget_changed = Arc::clone(&temp_budget_changed);
            let producer_changed = Arc::clone(&producer_changed);
            let send_changed = Arc::clone(&send_changed);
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
                            temp_budget_changed,
                            producer_changed,
                            send_changed,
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

    fn run_scheduler_worker(
        config: CacheConfig,
        layout: TouchedLayout,
        state: Arc<Mutex<CacheRuntimeState>>,
        state_changed: Arc<Condvar>,
        block_local_changed: Arc<Condvar>,
        resident_admission_changed: Arc<Condvar>,
        _temp_budget_changed: Arc<Condvar>,
        producer_changed: Arc<Condvar>,
        _send_changed: Arc<Condvar>,
        jobs: Arc<JobRuntime>,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: TempConcurrencyRecorder,
    ) {
        enum Dispatch {
            Exec(WorkerJob),
            Send(WorkerJob),
        }

        let wait_duration = config.dirty_scan_interval;
        let mut scan_due = false;

        loop {
            let dispatch = {
                let mut state_guard = state.lock().unwrap();
                loop {
                    if state_guard.stop_requested {
                        return;
                    }
                    if let Some(action) = Self::select_retired_temp_delete(&mut state_guard) {
                        #[cfg(any(test, feature = "test-hooks"))]
                        Self::record_temp_counts(&temp_concurrency, &state_guard);
                        break Dispatch::Exec(Self::background_job_from_action(action));
                    }
                    if let Some(action) =
                        Self::select_send_action(&config, &layout, &mut state_guard)
                            .expect("cache send planning must preserve invariants")
                    {
                        #[cfg(any(test, feature = "test-hooks"))]
                        Self::record_temp_counts(&temp_concurrency, &state_guard);
                        break Dispatch::Send(Self::background_job_from_action(action));
                    }
                    if scan_due || state_guard.force_flush_requested {
                        if let Some(action) =
                            Self::select_scan_producer_action(&config, &mut state_guard)
                                .expect("cache producer planning must preserve invariants")
                        {
                            #[cfg(any(test, feature = "test-hooks"))]
                            Self::record_temp_counts(&temp_concurrency, &state_guard);
                            break Dispatch::Exec(Self::background_job_from_action(action));
                        }
                        if state_guard.force_flush_requested {
                            state_guard.force_flush_requested = false;
                            Self::notify_runtime_condvars(
                                &state_changed,
                                &block_local_changed,
                                &resident_admission_changed,
                            );
                        }
                        scan_due = false;
                    }

                    let wait_result = producer_changed
                        .wait_timeout(state_guard, wait_duration)
                        .unwrap();
                    state_guard = wait_result.0;
                    if wait_result.1.timed_out() {
                        scan_due = true;
                    }
                }
            };

            match dispatch {
                Dispatch::Exec(job) => jobs.push_exec(job),
                Dispatch::Send(job) => jobs.push_send(job),
            }
        }
    }

    fn run_executor_worker(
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
            let Some(job) = jobs.pop_exec_wait(|| Self::stop_requested(&state)) else {
                return;
            };
            match job {
                WorkerJob::SnapshotTempWrite { queued, reply } => {
                    let result = Self::write_snapshot_temp(
                        &state,
                        &state_changed,
                        &block_local_changed,
                        &resident_admission_changed,
                        &temp_budget_changed,
                        &producer_changed,
                        &heavy_io_gate,
                        &temp,
                        queued,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &hooks,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &temp_concurrency,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &heavy_io,
                    );
                    Self::send_unit_reply(reply, result);
                }
                WorkerJob::DeleteTemp { block_index } => {
                    let _ = Self::delete_retired_temp(
                        &state,
                        &state_changed,
                        &block_local_changed,
                        &resident_admission_changed,
                        &heavy_io_gate,
                        &temp,
                        block_index,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &temp_concurrency,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &heavy_io,
                    );
                }
                WorkerJob::DrainPreWriteToTemp {
                    drain,
                    allow_deferred_failure,
                    reply,
                } => {
                    let result = Self::drain_pre_write_to_temp(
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
                        drain,
                        allow_deferred_failure,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &hooks,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &temp_concurrency,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &heavy_io,
                    );
                    Self::send_unit_reply(reply, result);
                }
                WorkerJob::LoadRemoteToResident {
                    block_index,
                    block_base,
                    reply,
                } => {
                    let result = Self::load_remote_to_resident(
                        &layout,
                        &state,
                        &state_changed,
                        &block_local_changed,
                        &resident_admission_changed,
                        &heavy_io_gate,
                        right.as_ref(),
                        block_index,
                        block_base,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &hooks,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &heavy_io,
                    );
                    let _ = reply.send(result);
                }
                WorkerJob::LoadRemoteForForegroundRead {
                    block_index,
                    block_base,
                    reply,
                } => {
                    let result = Self::load_remote_to_resident_for_read(
                        &layout,
                        &state,
                        &state_changed,
                        &block_local_changed,
                        &resident_admission_changed,
                        &heavy_io_gate,
                        right.as_ref(),
                        block_index,
                        block_base,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &hooks,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &heavy_io,
                    );
                    let _ = reply.send(result);
                }
                WorkerJob::LoadTempToResident { block_index, reply } => {
                    let result = Self::load_temp_to_resident(
                        &layout,
                        &state,
                        &state_changed,
                        &block_local_changed,
                        &resident_admission_changed,
                        &producer_changed,
                        &heavy_io_gate,
                        &temp,
                        block_index,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &temp_concurrency,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &heavy_io,
                    );
                    let _ = reply.send(result);
                }
                WorkerJob::ReadTempForForeground {
                    block_index,
                    valid_len,
                    reply,
                } => {
                    let result = Self::read_temp_for_foreground(
                        &state,
                        &state_changed,
                        &block_local_changed,
                        &resident_admission_changed,
                        &producer_changed,
                        &heavy_io_gate,
                        &temp,
                        block_index,
                        valid_len,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &heavy_io,
                    );
                    let _ = reply.send(result);
                }
                WorkerJob::MaterializePreWriteForForegroundRead {
                    reservation,
                    snapshot,
                    block_base,
                    reply,
                } => {
                    let result = Self::materialize_pre_write_to_resident_for_read(
                        &layout,
                        &state,
                        &state_changed,
                        &block_local_changed,
                        &resident_admission_changed,
                        &heavy_io_gate,
                        right.as_ref(),
                        reservation,
                        snapshot,
                        block_base,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &hooks,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &heavy_io,
                    );
                    let _ = reply.send(result);
                }
                WorkerJob::FlushTempToRight { .. } => {
                    panic!("executor worker must not receive send job");
                }
            }
        }
    }

    fn run_send_worker(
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
            let Some(job) = jobs.pop_send_wait(|| Self::stop_requested(&state)) else {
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

    fn background_job_from_action(action: WorkerAction) -> WorkerJob {
        match action {
            WorkerAction::SnapshotTempWrite(queued) => WorkerJob::SnapshotTempWrite {
                queued,
                reply: None,
            },
            WorkerAction::FlushTemp {
                block_index,
                block_base,
            } => WorkerJob::FlushTempToRight {
                block_index,
                block_base,
            },
            WorkerAction::DeleteTemp { block_index } => WorkerJob::DeleteTemp { block_index },
            WorkerAction::DrainPreWrite(drain) => WorkerJob::DrainPreWriteToTemp {
                drain,
                allow_deferred_failure: true,
                reply: None,
            },
        }
    }

    fn stop_requested(state: &Arc<Mutex<CacheRuntimeState>>) -> bool {
        state.lock().unwrap().stop_requested
    }

    fn send_unit_reply(
        reply: Option<SyncSender<Result<(), CacheError>>>,
        result: Result<(), CacheError>,
    ) {
        if let Some(reply) = reply {
            let _ = reply.send(result);
        }
    }

    fn select_scan_producer_action(
        config: &CacheConfig,
        state: &mut CacheRuntimeState,
    ) -> Result<Option<WorkerAction>, CacheError> {
        if let Some(action) = Self::select_expired_pre_write_drain(config, state)? {
            return Ok(Some(action));
        }

        Self::reserve_snapshot_temp_write(config, state)
    }

    fn select_send_action(
        config: &CacheConfig,
        layout: &TouchedLayout,
        state: &mut CacheRuntimeState,
    ) -> Result<Option<WorkerAction>, CacheError> {
        if state.temp_flush_in_flight_count() >= config.temp_io_parallelism {
            return Ok(None);
        }

        if let Some(block_index) = state.select_alive_temp_for_flush() {
            state.reserve_temp_flush(block_index);
            return Ok(Some(WorkerAction::FlushTemp {
                block_index,
                block_base: layout.block_base(block_index)?,
            }));
        }

        Ok(None)
    }

    fn select_retired_temp_delete(state: &mut CacheRuntimeState) -> Option<WorkerAction> {
        let block_index = state.select_retired_temp_for_delete()?;
        state.reserve_temp_delete(block_index);
        Some(WorkerAction::DeleteTemp { block_index })
    }

    fn select_expired_pre_write_drain(
        config: &CacheConfig,
        state: &mut CacheRuntimeState,
    ) -> Result<Option<WorkerAction>, CacheError> {
        if !state.can_reserve_new_temp_slot(config.temp_slots) {
            return Ok(None);
        }

        let now = Instant::now();
        let ttl = if state.force_flush_requested {
            std::time::Duration::ZERO
        } else {
            config.pre_write_ttl
        };
        let block_index = match state
            .pre_write
            .select_expired_candidates(now, ttl)
            .into_iter()
            .find(|candidate| !state.has_active_temp_op(*candidate))
        {
            Some(block_index) => block_index,
            None => return Ok(None),
        };
        state.reserve_snapshot_temp_write(block_index, true);
        let (reservation, snapshot) = state
            .pre_write
            .reserve_temp_drain(block_index, PreWriteDrainCause::WorkerExpired)?
            .ok_or(CacheError::InvariantViolation(
                "worker pre_write drain reservation missing after selection",
            ))?;
        Ok(Some(WorkerAction::DrainPreWrite(QueuedPreWriteDrain {
            reservation,
            snapshot,
        })))
    }

    fn reserve_snapshot_temp_write(
        config: &CacheConfig,
        state: &mut CacheRuntimeState,
    ) -> Result<Option<WorkerAction>, CacheError> {
        if state.has_foreground_dirty_eviction_waiters() {
            return Ok(None);
        }

        let block_index = match state
            .resident
            .select_snapshot_candidate(|block_index| !state.has_active_temp_op(block_index))
        {
            Some(block_index) => block_index,
            None => return Ok(None),
        };
        let claims_new_live_slot = !state.has_resident_temp(block_index);
        if claims_new_live_slot && !state.can_reserve_new_temp_slot(config.temp_slots) {
            return Ok(None);
        }
        let data = {
            let entry = state
                .resident
                .get(block_index)
                .ok_or(CacheError::InvariantViolation(
                    "resident dirty block missing during worker snapshot reservation",
                ))?;
            entry.data.to_vec()
        };
        state.reserve_snapshot_temp_write(block_index, claims_new_live_slot);
        Ok(Some(WorkerAction::SnapshotTempWrite(QueuedTempWrite {
            reservation: super::super::state::TempWriteReservation { block_index, data },
            mode: SnapshotTempWriteMode::BackgroundResidentSnapshot,
        })))
    }

    #[cfg(test)]
    pub(in crate::cache) fn create_snapshot_temp_locked(
        config: &CacheConfig,
        state: &mut CacheRuntimeState,
        temp: &TempStore,
    ) -> Result<bool, CacheError> {
        let reservation = match Self::reserve_snapshot_temp_write(config, state)? {
            Some(WorkerAction::SnapshotTempWrite(reservation)) => reservation,
            Some(WorkerAction::FlushTemp { .. }) => {
                return Err(CacheError::InvariantViolation(
                    "snapshot reservation returned flush action",
                ));
            }
            Some(WorkerAction::DeleteTemp { .. }) => {
                return Err(CacheError::InvariantViolation(
                    "snapshot reservation returned delete action",
                ));
            }
            Some(WorkerAction::DrainPreWrite(_)) => {
                return Err(CacheError::InvariantViolation(
                    "snapshot reservation returned pre_write drain action",
                ));
            }
            None => return Ok(false),
        };
        let write_result = temp.write_block(
            reservation.reservation.block_index,
            &reservation.reservation.data,
        );
        state.finish_temp_op(
            reservation.reservation.block_index,
            TempOpKind::SnapshotWrite,
        );
        if write_result.is_err() {
            return Ok(false);
        }
        state
            .resident
            .clear_dirty_ranges(reservation.reservation.block_index)?;
        state.install_resident_temp(reservation.reservation.block_index);
        Ok(true)
    }

    fn write_snapshot_temp(
        state: &Arc<Mutex<CacheRuntimeState>>,
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
        temp_budget_changed: &Arc<Condvar>,
        producer_changed: &Arc<Condvar>,
        heavy_io_gate: &Arc<HeavyIoGate>,
        temp: &TempStore,
        reservation: QueuedTempWrite,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<(), CacheError> {
        let write_result = Self::execute_temp_write(
            heavy_io_gate.as_ref(),
            temp,
            reservation.reservation.block_index,
            &reservation.reservation.data,
            #[cfg(any(test, feature = "test-hooks"))]
            if matches!(
                reservation.mode,
                SnapshotTempWriteMode::ForegroundDirtyVictimEvict
            ) {
                Some((
                    hooks,
                    HookPoint::BeforeDirtyVictimSpillTempWrite,
                    HookPoint::AfterDirtyVictimSpillTempWrite,
                ))
            } else {
                None
            },
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
            #[cfg(any(test, feature = "test-hooks"))]
            HeavyIoStage::Worker,
        );

        let write_succeeded = write_result.is_ok();
        let mut state_guard = state.lock().unwrap();
        transitions::finish_snapshot_temp_write(
            &mut state_guard,
            &reservation,
            write_succeeded,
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
        write_result
    }

    fn load_remote_to_resident(
        layout: &TouchedLayout,
        state: &Arc<Mutex<CacheRuntimeState>>,
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
        heavy_io_gate: &Arc<HeavyIoGate>,
        right: &R,
        block_index: u64,
        block_base: u64,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<(), CacheError> {
        Self::load_remote_to_resident_internal(
            layout,
            state,
            state_changed,
            block_local_changed,
            resident_admission_changed,
            heavy_io_gate,
            right,
            block_index,
            block_base,
            false,
            #[cfg(any(test, feature = "test-hooks"))]
            hooks,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
        )
        .map(|_| ())
    }

    fn load_remote_to_resident_for_read(
        layout: &TouchedLayout,
        state: &Arc<Mutex<CacheRuntimeState>>,
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
        heavy_io_gate: &Arc<HeavyIoGate>,
        right: &R,
        block_index: u64,
        block_base: u64,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<Vec<u8>, CacheError> {
        Self::load_remote_to_resident_internal(
            layout,
            state,
            state_changed,
            block_local_changed,
            resident_admission_changed,
            heavy_io_gate,
            right,
            block_index,
            block_base,
            true,
            #[cfg(any(test, feature = "test-hooks"))]
            hooks,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
        )
    }

    fn load_remote_to_resident_internal(
        layout: &TouchedLayout,
        state: &Arc<Mutex<CacheRuntimeState>>,
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
        heavy_io_gate: &Arc<HeavyIoGate>,
        right: &R,
        block_index: u64,
        block_base: u64,
        echo_loaded_block: bool,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<Vec<u8>, CacheError> {
        let mut loaded_block = vec![0u8; layout.block_size_usize()?];
        let read_result = layout
            .validate_right_io(block_base, loaded_block.len())
            .and_then(|_| {
                Self::execute_right_read(
                    heavy_io_gate.as_ref(),
                    right,
                    block_base,
                    &mut loaded_block,
                    #[cfg(any(test, feature = "test-hooks"))]
                    hooks,
                    #[cfg(any(test, feature = "test-hooks"))]
                    heavy_io,
                    #[cfg(any(test, feature = "test-hooks"))]
                    HeavyIoStage::Worker,
                )
            });
        let reply_block = if echo_loaded_block {
            Some(loaded_block.clone())
        } else {
            None
        };

        let mut state_guard = state.lock().unwrap();
        let result = match read_result {
            Ok(()) => {
                transitions::finish_remote_load_success(&mut state_guard, block_index, loaded_block)
            }
            Err(read_error) => {
                match transitions::finish_remote_load_failure(&mut state_guard, block_index) {
                    Ok(()) => Err(read_error),
                    Err(rollback_error) => Err(rollback_error),
                }
            }
        };
        drop(state_guard);
        Self::notify_runtime_condvars(
            state_changed,
            block_local_changed,
            resident_admission_changed,
        );
        result?;
        Ok(reply_block.unwrap_or_default())
    }

    fn read_temp_for_foreground(
        state: &Arc<Mutex<CacheRuntimeState>>,
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
        producer_changed: &Arc<Condvar>,
        heavy_io_gate: &Arc<HeavyIoGate>,
        temp: &TempStore,
        block_index: u64,
        valid_len: usize,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<Vec<u8>, CacheError> {
        let mut loaded_block = vec![0u8; valid_len];
        let read_result = Self::execute_temp_read(
            heavy_io_gate.as_ref(),
            temp,
            block_index,
            &mut loaded_block,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
            #[cfg(any(test, feature = "test-hooks"))]
            HeavyIoStage::Worker,
        );

        let mut state_guard = state.lock().unwrap();
        let release_result = state_guard.finish_spilled_dirty_reader(block_index);
        drop(state_guard);
        Self::notify_runtime_condvars(
            state_changed,
            block_local_changed,
            resident_admission_changed,
        );
        producer_changed.notify_one();

        release_result?;
        read_result?;
        Ok(loaded_block)
    }

    fn load_temp_to_resident(
        layout: &TouchedLayout,
        state: &Arc<Mutex<CacheRuntimeState>>,
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
        producer_changed: &Arc<Condvar>,
        heavy_io_gate: &Arc<HeavyIoGate>,
        temp: &TempStore,
        block_index: u64,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<(), CacheError> {
        let mut loaded_block = vec![0u8; layout.block_size_usize()?];
        let read_result = Self::execute_temp_read(
            heavy_io_gate.as_ref(),
            temp,
            block_index,
            &mut loaded_block,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
            #[cfg(any(test, feature = "test-hooks"))]
            HeavyIoStage::Worker,
        );

        let mut state_guard = state.lock().unwrap();
        let result = match read_result {
            Ok(()) => {
                transitions::finish_temp_install_success(
                    &mut state_guard,
                    block_index,
                    loaded_block,
                )?;
                Self::record_resident_hit_locked(&mut state_guard, block_index)
            }
            Err(read_error) => {
                match transitions::finish_temp_install_failure(&mut state_guard, block_index) {
                    Ok(()) => Err(read_error),
                    Err(rollback_error) => Err(rollback_error),
                }
            }
        };
        #[cfg(any(test, feature = "test-hooks"))]
        Self::record_temp_counts(temp_concurrency, &state_guard);
        drop(state_guard);
        Self::notify_runtime_condvars(
            state_changed,
            block_local_changed,
            resident_admission_changed,
        );
        producer_changed.notify_one();
        result
    }

    fn materialize_pre_write_to_resident_for_read(
        layout: &TouchedLayout,
        state: &Arc<Mutex<CacheRuntimeState>>,
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
        heavy_io_gate: &Arc<HeavyIoGate>,
        right: &R,
        reservation: crate::pre_write::PreWriteReservation,
        snapshot: crate::pre_write::PreWriteSnapshot,
        block_base: u64,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<Vec<u8>, CacheError> {
        Self::materialize_pre_write_to_resident_internal(
            layout,
            state,
            state_changed,
            block_local_changed,
            resident_admission_changed,
            heavy_io_gate,
            right,
            reservation,
            snapshot,
            block_base,
            true,
            #[cfg(any(test, feature = "test-hooks"))]
            hooks,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
        )
    }

    fn materialize_pre_write_to_resident_internal(
        layout: &TouchedLayout,
        state: &Arc<Mutex<CacheRuntimeState>>,
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
        heavy_io_gate: &Arc<HeavyIoGate>,
        right: &R,
        reservation: crate::pre_write::PreWriteReservation,
        snapshot: crate::pre_write::PreWriteSnapshot,
        block_base: u64,
        echo_loaded_block: bool,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<Vec<u8>, CacheError> {
        let materialized_result = if snapshot.covered_ranges.len() == 1
            && snapshot.covered_ranges[0].start == 0
            && snapshot.covered_ranges[0].end == snapshot.data.len()
        {
            Ok(snapshot.data.clone())
        } else {
            (|| -> Result<Vec<u8>, CacheError> {
                let mut block = vec![0u8; layout.block_size_usize()?];
                layout.validate_right_io(block_base, block.len())?;
                Self::execute_right_read(
                    heavy_io_gate.as_ref(),
                    right,
                    block_base,
                    &mut block,
                    #[cfg(any(test, feature = "test-hooks"))]
                    hooks,
                    #[cfg(any(test, feature = "test-hooks"))]
                    heavy_io,
                    #[cfg(any(test, feature = "test-hooks"))]
                    HeavyIoStage::Worker,
                )?;
                crate::pre_write::ranges::overlay_ranges(
                    &snapshot.data,
                    &snapshot.covered_ranges,
                    &mut block,
                )?;
                Ok(block)
            })()
        };
        let materialized_block = match materialized_result {
            Ok(block) => block,
            Err(error) => {
                let mut state_guard = state.lock().unwrap();
                let rollback_result = transitions::finish_pre_write_materialize_failure(
                    &mut state_guard,
                    &reservation,
                );
                drop(state_guard);
                Self::notify_runtime_condvars(
                    state_changed,
                    block_local_changed,
                    resident_admission_changed,
                );
                rollback_result?;
                return Err(error);
            }
        };
        let reply_block = if echo_loaded_block {
            Some(materialized_block.clone())
        } else {
            None
        };

        let mut state_guard = state.lock().unwrap();
        let result = transitions::finish_pre_write_materialize_success(
            &mut state_guard,
            &reservation,
            materialized_block,
            &snapshot.covered_ranges,
        );
        let final_result = if let Err(error) = result {
            let _ =
                transitions::finish_pre_write_materialize_failure(&mut state_guard, &reservation);
            Err(error)
        } else {
            Ok(())
        };
        drop(state_guard);
        Self::notify_runtime_condvars(
            state_changed,
            block_local_changed,
            resident_admission_changed,
        );
        final_result?;
        Ok(reply_block.unwrap_or_default())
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

    fn delete_retired_temp(
        state: &Arc<Mutex<CacheRuntimeState>>,
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
        heavy_io_gate: &Arc<HeavyIoGate>,
        temp: &TempStore,
        block_index: u64,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<(), CacheError> {
        let delete_result = Self::execute_temp_delete(
            heavy_io_gate.as_ref(),
            temp,
            block_index,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
            #[cfg(any(test, feature = "test-hooks"))]
            HeavyIoStage::Worker,
        );

        let mut state_guard = state.lock().unwrap();
        transitions::finish_temp_delete(
            &mut state_guard,
            block_index,
            delete_result.is_ok(),
            #[cfg(any(test, feature = "test-hooks"))]
            temp_concurrency,
        )?;

        drop(state_guard);
        Self::notify_runtime_condvars(
            state_changed,
            block_local_changed,
            resident_admission_changed,
        );
        delete_result
    }

    fn drain_pre_write_to_temp(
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
        drain: QueuedPreWriteDrain,
        allow_deferred_failure: bool,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<(), CacheError> {
        let block_base = layout.block_base(drain.reservation.block_index)?;
        let materialized_block = if drain.snapshot.covered_ranges.len() == 1
            && drain.snapshot.covered_ranges[0].start == 0
            && drain.snapshot.covered_ranges[0].end == drain.snapshot.data.len()
        {
            drain.snapshot.data.clone()
        } else {
            let read_result = (|| -> Result<Vec<u8>, CacheError> {
                let mut block = vec![0u8; layout.block_size_usize()?];
                layout.validate_right_io(block_base, block.len())?;
                Self::execute_right_read(
                    heavy_io_gate.as_ref(),
                    right,
                    block_base,
                    &mut block,
                    #[cfg(any(test, feature = "test-hooks"))]
                    hooks,
                    #[cfg(any(test, feature = "test-hooks"))]
                    heavy_io,
                    #[cfg(any(test, feature = "test-hooks"))]
                    HeavyIoStage::Worker,
                )?;
                crate::pre_write::ranges::overlay_ranges(
                    &drain.snapshot.data,
                    &drain.snapshot.covered_ranges,
                    &mut block,
                )?;
                Ok(block)
            })();
            if let Err(read_error) = read_result {
                let mut state_guard = state.lock().unwrap();
                let cancel_result = transitions::cancel_pre_write_temp_write(
                    &mut state_guard,
                    &drain.reservation,
                    #[cfg(any(test, feature = "test-hooks"))]
                    temp_concurrency,
                );
                drop(state_guard);
                Self::notify_runtime_condvars(
                    state_changed,
                    block_local_changed,
                    resident_admission_changed,
                );
                temp_budget_changed.notify_one();
                producer_changed.notify_one();
                if allow_deferred_failure {
                    cancel_result?;
                    return Ok(());
                }
                cancel_result?;
                return Err(read_error);
            }
            read_result.expect("pre_write read result must be ok after err branch")
        };

        let write_result = Self::execute_temp_write(
            heavy_io_gate.as_ref(),
            temp,
            drain.reservation.block_index,
            &materialized_block,
            #[cfg(any(test, feature = "test-hooks"))]
            None,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
            #[cfg(any(test, feature = "test-hooks"))]
            HeavyIoStage::Worker,
        );
        let write_succeeded = write_result.is_ok();
        let mut state_guard = state.lock().unwrap();
        transitions::finish_pre_write_temp_write(
            &mut state_guard,
            &drain.reservation,
            drain.snapshot.valid_len,
            write_succeeded,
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

        if allow_deferred_failure {
            return Ok(());
        }
        write_result
    }

    #[cfg(any(test, feature = "test-hooks"))]
    fn record_temp_counts(temp_concurrency: &TempConcurrencyRecorder, state: &CacheRuntimeState) {
        temp_concurrency.record_in_flight(state.temp_in_flight_count());
        temp_concurrency.record_flush_in_flight(state.temp_flush_in_flight_count());
        temp_concurrency
            .record_snapshot_write_in_flight(state.temp_snapshot_write_in_flight_count());
        temp_concurrency.record_live(state.temp_live_count());
    }

    fn notify_runtime_condvars(
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
    ) {
        state_changed.notify_all();
        block_local_changed.notify_all();
        resident_admission_changed.notify_all();
    }
}
