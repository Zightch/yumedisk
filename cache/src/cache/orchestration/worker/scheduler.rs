use std::sync::{Arc, Condvar, Mutex};
use std::time::Instant;

use super::super::{JobRuntime, WorkerJob};
use crate::AtIo;
use crate::CacheConfig;
use crate::CacheError;
use crate::cache::Cache;
#[cfg(test)]
use crate::cache::state::TempOpKind;
use crate::cache::state::{
    CacheRuntimeState, QueuedPreWriteDrain, QueuedTempWrite, SnapshotTempWriteMode,
    TempWriteReservation, WorkerAction,
};
use crate::pre_write::PreWriteDrainCause;
#[cfg(test)]
use crate::temp::TempStore;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::TempConcurrencyRecorder;
use crate::touched::TouchedLayout;

impl<R: AtIo + 'static> Cache<R> {
    pub(super) fn run_scheduler_worker(
        config: CacheConfig,
        layout: TouchedLayout,
        state: Arc<Mutex<CacheRuntimeState>>,
        state_changed: Arc<Condvar>,
        block_local_changed: Arc<Condvar>,
        resident_admission_changed: Arc<Condvar>,
        producer_changed: Arc<Condvar>,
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
            reservation: TempWriteReservation { block_index, data },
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
}
