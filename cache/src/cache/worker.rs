use std::sync::{Arc, Condvar, Mutex};
use std::thread::{self, JoinHandle};
use std::time::Duration;

use super::Cache;
use super::state::{
    CacheState, ResidentTemp, TempLifecycle, TempOpKind, TempWriteReservation, WorkerAction,
};
use crate::block::BlockLayout;
use crate::temp::TempStore;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{HookPoint, TempConcurrencyRecorder, TestHooks};
use crate::{AtIo, CacheConfig, CacheError};

impl<R: AtIo + 'static> Cache<R> {
    pub(super) fn spawn_flush_workers(
        config: CacheConfig,
        layout: BlockLayout,
        state: Arc<Mutex<CacheState>>,
        state_changed: Arc<Condvar>,
        temp: TempStore,
        right: Arc<R>,
        #[cfg(any(test, feature = "test-hooks"))] hooks: TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: TempConcurrencyRecorder,
    ) -> Vec<JoinHandle<()>> {
        (0..config.temp_slots)
            .map(|worker_index| {
                let config = config.clone();
                let layout = layout.clone();
                let state = Arc::clone(&state);
                let state_changed = Arc::clone(&state_changed);
                let temp = temp.clone();
                let right = Arc::clone(&right);
                #[cfg(any(test, feature = "test-hooks"))]
                let hooks = hooks.clone();
                #[cfg(any(test, feature = "test-hooks"))]
                let temp_concurrency = temp_concurrency.clone();
                thread::Builder::new()
                    .name(format!("cache-flush-worker-{worker_index}"))
                    .spawn(move || {
                        Self::run_flush_worker(
                            config,
                            layout,
                            state,
                            state_changed,
                            temp,
                            right,
                            #[cfg(any(test, feature = "test-hooks"))]
                            hooks,
                            #[cfg(any(test, feature = "test-hooks"))]
                            temp_concurrency,
                        );
                    })
                    .expect("cache flush worker thread must start")
            })
            .collect()
    }

    fn run_flush_worker(
        config: CacheConfig,
        layout: BlockLayout,
        state: Arc<Mutex<CacheState>>,
        state_changed: Arc<Condvar>,
        temp: TempStore,
        right: Arc<R>,
        #[cfg(any(test, feature = "test-hooks"))] hooks: TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: TempConcurrencyRecorder,
    ) {
        let wait_duration = Self::worker_wait_duration(config.dirty_scan_interval);
        let mut scan_due = false;

        loop {
            let action = {
                let mut state_guard = state.lock().unwrap();
                loop {
                    if state_guard.stop_requested {
                        return;
                    }
                    if scan_due || state_guard.force_flush_requested {
                        if let Some(action) =
                            Self::select_worker_action(&config, &layout, &mut state_guard)
                                .expect("cache worker planning must preserve invariants")
                        {
                            #[cfg(any(test, feature = "test-hooks"))]
                            {
                                temp_concurrency
                                    .record_in_flight(state_guard.temp_in_flight_count());
                                temp_concurrency.record_live(state_guard.temp_live_count());
                            }
                            break action;
                        }
                        if state_guard.force_flush_requested {
                            state_guard.force_flush_requested = false;
                            state_changed.notify_all();
                        }
                        scan_due = false;
                    }

                    let wait_result = state_changed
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
                        &temp,
                        reservation,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &temp_concurrency,
                    )
                    .expect("cache worker snapshot write must preserve invariants");
                }
                WorkerAction::FlushTemp {
                    block_index,
                    block_base,
                } => {
                    Self::flush_active_temp(
                        &layout,
                        &state,
                        &state_changed,
                        &temp,
                        right.as_ref(),
                        block_index,
                        block_base,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &hooks,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &temp_concurrency,
                    )
                    .expect("cache worker temp flush must preserve invariants");
                }
                WorkerAction::DeleteTemp { block_index } => {
                    let _ = Self::delete_retired_temp(
                        &state,
                        &state_changed,
                        &temp,
                        block_index,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &temp_concurrency,
                    );
                }
            }
        }
    }

    fn worker_wait_duration(interval: Duration) -> Duration {
        if interval.is_zero() {
            Duration::from_millis(1)
        } else {
            interval
        }
    }

    fn select_worker_action(
        config: &CacheConfig,
        layout: &BlockLayout,
        state: &mut CacheState,
    ) -> Result<Option<WorkerAction>, CacheError> {
        if state.temp_in_flight_count() >= config.temp_slots {
            return Ok(None);
        }

        if let Some(action) = Self::select_existing_temp_flush(config, layout, state)? {
            return Ok(Some(action));
        }

        if let Some(action) = Self::select_retired_temp_delete(state) {
            return Ok(Some(action));
        }

        Self::reserve_snapshot_temp_write(config, state)
    }

    fn select_existing_temp_flush(
        config: &CacheConfig,
        layout: &BlockLayout,
        state: &mut CacheState,
    ) -> Result<Option<WorkerAction>, CacheError> {
        if state.temp_in_flight_count() >= config.temp_slots {
            return Ok(None);
        }

        let spilled_block_index = state
            .spilled_dirty
            .keys()
            .copied()
            .filter(|block_index| !state.has_any_temp_op(*block_index))
            .filter(|block_index| {
                state
                    .spilled_dirty
                    .get(block_index)
                    .is_some_and(|spilled| spilled.lifecycle == TempLifecycle::Alive)
            })
            .min();
        if let Some(block_index) = spilled_block_index {
            let replaced = state.active_temp_ops.insert(block_index, TempOpKind::Flush);
            debug_assert!(replaced.is_none());
            return Ok(Some(WorkerAction::FlushTemp {
                block_index,
                block_base: layout.block_base(block_index)?,
            }));
        }

        let resident_block_index = state
            .resident_temp
            .keys()
            .copied()
            .filter(|block_index| !state.has_any_temp_op(*block_index))
            .filter(|block_index| {
                state
                    .resident_temp
                    .get(block_index)
                    .is_some_and(|temp| temp.lifecycle == TempLifecycle::Alive)
            })
            .min();
        if let Some(block_index) = resident_block_index {
            let replaced = state.active_temp_ops.insert(block_index, TempOpKind::Flush);
            debug_assert!(replaced.is_none());
            return Ok(Some(WorkerAction::FlushTemp {
                block_index,
                block_base: layout.block_base(block_index)?,
            }));
        }

        Ok(None)
    }

    fn select_retired_temp_delete(state: &mut CacheState) -> Option<WorkerAction> {
        let block_index = state
            .spilled_dirty
            .keys()
            .chain(state.resident_temp.keys())
            .copied()
            .filter(|block_index| state.can_delete_temp(*block_index))
            .min()?;
        let replaced = state.active_temp_ops.insert(block_index, TempOpKind::Delete);
        debug_assert!(replaced.is_none());
        Some(WorkerAction::DeleteTemp { block_index })
    }

    fn reserve_snapshot_temp_write(
        config: &CacheConfig,
        state: &mut CacheState,
    ) -> Result<Option<WorkerAction>, CacheError> {
        if state.foreground_dirty_eviction_waiters > 0 {
            return Ok(None);
        }
        if state.temp_live_count() >= config.temp_slots
            || state.temp_in_flight_count() >= config.temp_slots
        {
            return Ok(None);
        }

        let block_index = match state
            .resident
            .select_snapshot_candidate(|block_index| !state.has_any_temp_op(block_index))
        {
            Some(block_index) => block_index,
            None => return Ok(None),
        };
        let data = {
            let entry = state
                .resident
                .get(block_index)
                .ok_or(CacheError::InvariantViolation(
                    "resident dirty block missing during worker snapshot reservation",
                ))?;
            entry.data.to_vec()
        };
        let replaced = state
            .active_temp_ops
            .insert(block_index, TempOpKind::SnapshotWrite);
        debug_assert!(replaced.is_none());
        Ok(Some(WorkerAction::SnapshotTempWrite(
            TempWriteReservation { block_index, data },
        )))
    }

    #[cfg(test)]
    pub(super) fn create_snapshot_temp_locked(
        config: &CacheConfig,
        state: &mut CacheState,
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
            None => return Ok(false),
        };
        let write_result = temp.write_block(reservation.block_index, &reservation.data);
        let removed = state.active_temp_ops.remove(&reservation.block_index);
        debug_assert_eq!(removed, Some(TempOpKind::SnapshotWrite));
        if write_result.is_err() {
            return Ok(false);
        }
        state.resident.clear_dirty_ranges(reservation.block_index)?;
        state
            .resident_temp
            .insert(
                reservation.block_index,
                ResidentTemp {
                    lifecycle: TempLifecycle::Alive,
                },
            );
        Ok(true)
    }

    fn write_snapshot_temp(
        state: &Arc<Mutex<CacheState>>,
        state_changed: &Arc<Condvar>,
        temp: &TempStore,
        reservation: TempWriteReservation,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
    ) -> Result<(), CacheError> {
        let write_result = temp.write_block(reservation.block_index, &reservation.data);

        let mut state_guard = state.lock().unwrap();
        let removed = state_guard.active_temp_ops.remove(&reservation.block_index);
        debug_assert_eq!(removed, Some(TempOpKind::SnapshotWrite));
        if write_result.is_ok() {
            state_guard
                .resident
                .clear_dirty_ranges(reservation.block_index)?;
            state_guard
                .resident_temp
                .insert(
                    reservation.block_index,
                    ResidentTemp {
                        lifecycle: TempLifecycle::Alive,
                    },
                );
        }

        #[cfg(any(test, feature = "test-hooks"))]
        {
            temp_concurrency.record_completion(TempOpKind::SnapshotWrite);
            temp_concurrency.record_in_flight(state_guard.temp_in_flight_count());
            temp_concurrency.record_live(state_guard.temp_live_count());
        }

        drop(state_guard);
        state_changed.notify_all();
        Ok(())
    }

    fn flush_active_temp(
        layout: &BlockLayout,
        state: &Arc<Mutex<CacheState>>,
        state_changed: &Arc<Condvar>,
        temp: &TempStore,
        right: &R,
        block_index: u64,
        block_base: u64,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
    ) -> Result<(), CacheError> {
        let mut temp_buffer = vec![0u8; layout.block_size_usize()?];
        let read_result = temp.read_block(block_index, &mut temp_buffer);
        if read_result.is_err() {
            let _ = temp.remove_block(block_index);

            let mut state_guard = state.lock().unwrap();
            let removed = state_guard.active_temp_ops.remove(&block_index);
            debug_assert_eq!(removed, Some(TempOpKind::Flush));
            let removed_spilled = state_guard.spilled_dirty.remove(&block_index).is_some();
            let removed_resident = state_guard.resident_temp.remove(&block_index).is_some();
            if !removed_spilled && !removed_resident {
                return Err(CacheError::InvariantViolation(
                    "temp read failed for block missing from resident_temp and spilled tables",
                ));
            }

            #[cfg(any(test, feature = "test-hooks"))]
            {
                temp_concurrency.record_completion(TempOpKind::Flush);
                temp_concurrency.record_in_flight(state_guard.temp_in_flight_count());
                temp_concurrency.record_live(state_guard.temp_live_count());
            }

            drop(state_guard);
            state_changed.notify_all();
            return Ok(());
        }

        let flush_result = layout
            .validate_right_io(block_base, temp_buffer.len())
            .and_then(|_| {
                #[cfg(any(test, feature = "test-hooks"))]
                hooks.reach_gate(HookPoint::BeforeRightWrite);
                let result = right.write_at(block_base, &temp_buffer);
                #[cfg(any(test, feature = "test-hooks"))]
                hooks.reach_gate(HookPoint::AfterRightWrite);
                result
            });

        let mut state_guard = state.lock().unwrap();
        let removed = state_guard.active_temp_ops.remove(&block_index);
        debug_assert_eq!(removed, Some(TempOpKind::Flush));
        if flush_result.is_err() {
            #[cfg(any(test, feature = "test-hooks"))]
            {
                temp_concurrency.record_completion(TempOpKind::Flush);
                temp_concurrency.record_in_flight(state_guard.temp_in_flight_count());
                temp_concurrency.record_live(state_guard.temp_live_count());
            }

            drop(state_guard);
            state_changed.notify_all();
            return Ok(());
        }
        Self::finish_flush_success(&mut state_guard, block_index)?;

        #[cfg(any(test, feature = "test-hooks"))]
        {
            temp_concurrency.record_completion(TempOpKind::Flush);
            temp_concurrency.record_in_flight(state_guard.temp_in_flight_count());
            temp_concurrency.record_live(state_guard.temp_live_count());
        }

        drop(state_guard);
        #[cfg(any(test, feature = "test-hooks"))]
        hooks.reach_gate(HookPoint::AfterTempRightWriteAckBeforeRetire);
        state_changed.notify_all();
        Ok(())
    }

    fn finish_flush_success(state: &mut CacheState, block_index: u64) -> Result<(), CacheError> {
        state.retire_temp_after_flush_success(block_index)
    }

    fn delete_retired_temp(
        state: &Arc<Mutex<CacheState>>,
        state_changed: &Arc<Condvar>,
        temp: &TempStore,
        block_index: u64,
        #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
    ) -> Result<(), CacheError> {
        let delete_result = temp.remove_block(block_index);

        let mut state_guard = state.lock().unwrap();
        let removed = state_guard.active_temp_ops.remove(&block_index);
        debug_assert_eq!(removed, Some(TempOpKind::Delete));
        if delete_result.is_ok() {
            state_guard.remove_retired_temp(block_index)?;
        }

        #[cfg(any(test, feature = "test-hooks"))]
        {
            temp_concurrency.record_completion(TempOpKind::Delete);
            temp_concurrency.record_in_flight(state_guard.temp_in_flight_count());
            temp_concurrency.record_live(state_guard.temp_live_count());
        }

        drop(state_guard);
        state_changed.notify_all();
        delete_result
    }
}
