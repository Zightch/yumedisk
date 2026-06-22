use std::sync::{Arc, Condvar, Mutex};
use std::thread::{self, JoinHandle};
use std::time::Instant;

use super::super::Cache;
use super::super::state::{
    CacheRuntimeState, QueuedPreWriteDrain, QueuedTempWrite, SnapshotTempWriteMode, TempOpKind,
    WorkerAction,
};
use super::transitions;
use crate::pre_write::PreWriteDrainCause;
use crate::temp::TempStore;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{
    HeavyIoKind, HeavyIoRecorder, HeavyIoStage, HookPoint, TempConcurrencyRecorder, TestHooks,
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
        temp: TempStore,
        right: Arc<R>,
        #[cfg(any(test, feature = "test-hooks"))] hooks: TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: TempConcurrencyRecorder,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: HeavyIoRecorder,
    ) -> Vec<JoinHandle<()>> {
        let mut workers = Vec::with_capacity(config.temp_io_parallelism + 1);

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
                    .name("cache-producer-worker".to_string())
                    .spawn(move || {
                        Self::run_producer_worker(
                            config,
                            layout,
                            state,
                            state_changed,
                            block_local_changed,
                            resident_admission_changed,
                            temp_budget_changed,
                            producer_changed,
                            send_changed,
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
                    .expect("cache producer worker thread must start"),
            );
        }

        for worker_index in 0..config.temp_io_parallelism {
            let config = config.clone();
            let layout = layout.clone();
            let state = Arc::clone(&state);
            let state_changed = Arc::clone(&state_changed);
            let block_local_changed = Arc::clone(&block_local_changed);
            let resident_admission_changed = Arc::clone(&resident_admission_changed);
            let temp_budget_changed = Arc::clone(&temp_budget_changed);
            let producer_changed = Arc::clone(&producer_changed);
            let send_changed = Arc::clone(&send_changed);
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
                            config,
                            layout,
                            state,
                            state_changed,
                            block_local_changed,
                            resident_admission_changed,
                            temp_budget_changed,
                            producer_changed,
                            send_changed,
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

    fn run_producer_worker(
        config: CacheConfig,
        layout: TouchedLayout,
        state: Arc<Mutex<CacheRuntimeState>>,
        state_changed: Arc<Condvar>,
        block_local_changed: Arc<Condvar>,
        resident_admission_changed: Arc<Condvar>,
        temp_budget_changed: Arc<Condvar>,
        producer_changed: Arc<Condvar>,
        send_changed: Arc<Condvar>,
        temp: TempStore,
        right: Arc<R>,
        #[cfg(any(test, feature = "test-hooks"))] hooks: TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: TempConcurrencyRecorder,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: HeavyIoRecorder,
    ) {
        let wait_duration = config.dirty_scan_interval;
        let mut scan_due = false;

        loop {
            let action = {
                let mut state_guard = state.lock().unwrap();
                loop {
                    if state_guard.stop_requested {
                        return;
                    }
                    if let Some(action) = Self::select_retired_temp_delete(&mut state_guard) {
                        #[cfg(any(test, feature = "test-hooks"))]
                        Self::record_temp_counts(&temp_concurrency, &state_guard);
                        break action;
                    }
                    if scan_due || state_guard.force_flush_requested {
                        if let Some(action) = Self::select_scan_producer_action(
                            &config,
                            &mut state_guard,
                        )
                        .expect("cache producer planning must preserve invariants")
                        {
                            #[cfg(any(test, feature = "test-hooks"))]
                            Self::record_temp_counts(&temp_concurrency, &state_guard);
                            break action;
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

            match action {
                WorkerAction::SnapshotTempWrite(reservation) => {
                    Self::write_snapshot_temp(
                        &state,
                        &state_changed,
                        &block_local_changed,
                        &resident_admission_changed,
                        &temp_budget_changed,
                        &send_changed,
                        &temp,
                        reservation,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &hooks,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &temp_concurrency,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &heavy_io,
                    )
                    .expect("cache producer snapshot write must preserve invariants");
                }
                WorkerAction::DeleteTemp { block_index } => {
                    let _ = Self::delete_retired_temp(
                        &state,
                        &state_changed,
                        &block_local_changed,
                        &resident_admission_changed,
                        &temp,
                        block_index,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &temp_concurrency,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &heavy_io,
                    );
                }
                WorkerAction::DrainPreWrite(drain) => {
                    Self::drain_pre_write_to_temp(
                        &layout,
                        &state,
                        &state_changed,
                        &block_local_changed,
                        &resident_admission_changed,
                        &temp_budget_changed,
                        &send_changed,
                        &temp,
                        right.as_ref(),
                        drain,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &hooks,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &temp_concurrency,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &heavy_io,
                    )
                    .expect("cache producer pre_write drain must preserve invariants");
                }
                WorkerAction::FlushTemp { .. } => {
                    panic!("producer worker must not receive flush action");
                }
            }
        }
    }

    fn run_send_worker(
        config: CacheConfig,
        layout: TouchedLayout,
        state: Arc<Mutex<CacheRuntimeState>>,
        state_changed: Arc<Condvar>,
        block_local_changed: Arc<Condvar>,
        resident_admission_changed: Arc<Condvar>,
        temp_budget_changed: Arc<Condvar>,
        producer_changed: Arc<Condvar>,
        send_changed: Arc<Condvar>,
        temp: TempStore,
        right: Arc<R>,
        #[cfg(any(test, feature = "test-hooks"))] hooks: TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: TempConcurrencyRecorder,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: HeavyIoRecorder,
    ) {
        loop {
            let action = {
                let mut state_guard = state.lock().unwrap();
                loop {
                    if state_guard.stop_requested {
                        return;
                    }
                    if let Some(action) =
                        Self::select_send_action(&config, &layout, &mut state_guard)
                            .expect("cache send planning must preserve invariants")
                    {
                        #[cfg(any(test, feature = "test-hooks"))]
                        Self::record_temp_counts(&temp_concurrency, &state_guard);
                        break action;
                    }
                    state_guard = send_changed.wait(state_guard).unwrap();
                }
            };

            match action {
                WorkerAction::FlushTemp {
                    block_index,
                    block_base,
                } => {
                    Self::flush_active_temp(
                        &layout,
                        &state,
                        &state_changed,
                        &block_local_changed,
                        &resident_admission_changed,
                        &temp_budget_changed,
                        &producer_changed,
                        &send_changed,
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
                    )
                    .expect("cache send worker temp flush must preserve invariants");
                }
                WorkerAction::SnapshotTempWrite(_) | WorkerAction::DeleteTemp { .. }
                | WorkerAction::DrainPreWrite(_) => {
                    panic!("send worker must only receive flush action");
                }
            }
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
            .next()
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
        send_changed: &Arc<Condvar>,
        temp: &TempStore,
        reservation: QueuedTempWrite,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<(), CacheError> {
        #[cfg(any(test, feature = "test-hooks"))]
        let started_at = Instant::now();
        #[cfg(any(test, feature = "test-hooks"))]
        if matches!(reservation.mode, SnapshotTempWriteMode::ForegroundDirtyVictimEvict) {
            hooks.reach_gate(HookPoint::BeforeDirtyVictimSpillTempWrite);
        }
        let write_result = temp.write_block(
            reservation.reservation.block_index,
            &reservation.reservation.data,
        );
        #[cfg(any(test, feature = "test-hooks"))]
        heavy_io.record(
            HeavyIoStage::Worker,
            HeavyIoKind::TempWrite,
            reservation.reservation.data.len(),
            started_at.elapsed(),
        );
        #[cfg(any(test, feature = "test-hooks"))]
        if matches!(reservation.mode, SnapshotTempWriteMode::ForegroundDirtyVictimEvict) {
            hooks.reach_gate(HookPoint::AfterDirtyVictimSpillTempWrite);
        }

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
        if write_succeeded {
            send_changed.notify_one();
        }
        Ok(())
    }

    fn flush_active_temp(
        layout: &TouchedLayout,
        state: &Arc<Mutex<CacheRuntimeState>>,
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
        temp_budget_changed: &Arc<Condvar>,
        producer_changed: &Arc<Condvar>,
        send_changed: &Arc<Condvar>,
        temp: &TempStore,
        right: &R,
        block_index: u64,
        block_base: u64,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<(), CacheError> {
        let mut temp_buffer = vec![0u8; layout.block_size_usize()?];
        #[cfg(any(test, feature = "test-hooks"))]
        let temp_read_started_at = Instant::now();
        let read_result = temp.read_block(block_index, &mut temp_buffer);
        #[cfg(any(test, feature = "test-hooks"))]
        heavy_io.record(
            HeavyIoStage::Worker,
            HeavyIoKind::TempRead,
            temp_buffer.len(),
            temp_read_started_at.elapsed(),
        );
        if read_result.is_err() {
            #[cfg(any(test, feature = "test-hooks"))]
            let temp_delete_started_at = Instant::now();
            let _ = temp.remove_block(block_index);
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io.record(
                HeavyIoStage::Worker,
                HeavyIoKind::TempDelete,
                0,
                temp_delete_started_at.elapsed(),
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
            send_changed.notify_one();
            return Ok(());
        }

        let flush_result = layout
            .validate_right_io(block_base, temp_buffer.len())
            .and_then(|_| {
                #[cfg(any(test, feature = "test-hooks"))]
                let right_write_started_at = Instant::now();
                #[cfg(any(test, feature = "test-hooks"))]
                hooks.reach_gate(HookPoint::BeforeRightWrite);
                let result = right.write_at(block_base, &temp_buffer);
                #[cfg(any(test, feature = "test-hooks"))]
                hooks.reach_gate(HookPoint::AfterRightWrite);
                #[cfg(any(test, feature = "test-hooks"))]
                heavy_io.record(
                    HeavyIoStage::Worker,
                    HeavyIoKind::RightWrite,
                    temp_buffer.len(),
                    right_write_started_at.elapsed(),
                );
                result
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
        if flush_result.is_ok() {
            producer_changed.notify_one();
        }
        send_changed.notify_one();
        Ok(())
    }

    fn delete_retired_temp(
        state: &Arc<Mutex<CacheRuntimeState>>,
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
        temp: &TempStore,
        block_index: u64,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<(), CacheError> {
        #[cfg(any(test, feature = "test-hooks"))]
        let started_at = Instant::now();
        let delete_result = temp.remove_block(block_index);
        #[cfg(any(test, feature = "test-hooks"))]
        heavy_io.record(
            HeavyIoStage::Worker,
            HeavyIoKind::TempDelete,
            0,
            started_at.elapsed(),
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
        send_changed: &Arc<Condvar>,
        temp: &TempStore,
        right: &R,
        drain: QueuedPreWriteDrain,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<(), CacheError> {
        let block_base = layout.block_base(drain.reservation.block_index)?;
        let mut materialized_block = if drain.snapshot.covered_ranges.len() == 1
            && drain.snapshot.covered_ranges[0].start == 0
            && drain.snapshot.covered_ranges[0].end == drain.snapshot.data.len()
        {
            drain.snapshot.data.clone()
        } else {
            let mut block = vec![0u8; layout.block_size_usize()?];
            layout.validate_right_io(block_base, block.len())?;
            #[cfg(any(test, feature = "test-hooks"))]
            let right_read_started_at = Instant::now();
            #[cfg(any(test, feature = "test-hooks"))]
            hooks.reach_gate(HookPoint::BeforeRightRead);
            let read_result = right.read_at(block_base, &mut block);
            #[cfg(any(test, feature = "test-hooks"))]
            hooks.reach_gate(HookPoint::AfterRightRead);
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io.record(
                HeavyIoStage::Worker,
                HeavyIoKind::RightRead,
                block.len(),
                right_read_started_at.elapsed(),
            );
            if read_result.is_err() {
                let mut state_guard = state.lock().unwrap();
                transitions::cancel_pre_write_reservation(&mut state_guard, &drain.reservation)?;
                state_guard.finish_temp_op(drain.reservation.block_index, TempOpKind::SnapshotWrite);
                #[cfg(any(test, feature = "test-hooks"))]
                {
                    temp_concurrency.record_completion(TempOpKind::SnapshotWrite);
                    Self::record_temp_counts(temp_concurrency, &state_guard);
                }
                drop(state_guard);
                Self::notify_runtime_condvars(
                    state_changed,
                    block_local_changed,
                    resident_admission_changed,
                );
                temp_budget_changed.notify_one();
                return Ok(());
            }
            crate::pre_write::ranges::overlay_ranges(
                &drain.snapshot.data,
                &drain.snapshot.covered_ranges,
                &mut block,
            )?;
            block
        };
        materialized_block.truncate(drain.snapshot.valid_len);

        #[cfg(any(test, feature = "test-hooks"))]
        let temp_write_started_at = Instant::now();
        let write_result = temp.write_block(drain.reservation.block_index, &materialized_block);
        #[cfg(any(test, feature = "test-hooks"))]
        heavy_io.record(
            HeavyIoStage::Worker,
            HeavyIoKind::TempWrite,
            materialized_block.len(),
            temp_write_started_at.elapsed(),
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
        if write_succeeded {
            send_changed.notify_one();
        }
        Ok(())
    }

    #[cfg(any(test, feature = "test-hooks"))]
    fn record_temp_counts(
        temp_concurrency: &TempConcurrencyRecorder,
        state: &CacheRuntimeState,
    ) {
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
