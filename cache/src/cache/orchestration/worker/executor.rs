use std::sync::{Arc, Condvar, Mutex};

use super::super::transitions;
use super::super::{JobRuntime, WorkerJob};
use crate::AtIo;
use crate::CacheError;
use crate::cache::Cache;
use crate::cache::heavy_io_gate::HeavyIoGate;
#[cfg(any(test, feature = "test-hooks"))]
use crate::cache::state::SnapshotTempWriteMode;
use crate::cache::state::{CacheRuntimeState, QueuedPreWriteDrain, QueuedTempWrite};
use crate::pre_write::{PreWriteReservation, PreWriteSnapshot};
use crate::temp::TempStore;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{
    HeavyIoRecorder, HeavyIoStage, HookPoint, TempConcurrencyRecorder, TestHooks,
};
use crate::touched::TouchedLayout;

impl<R: AtIo + 'static> Cache<R> {
    pub(super) fn run_executor_worker(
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
            let Some(job) = jobs.pop_exec_wait() else {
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
        reservation: PreWriteReservation,
        snapshot: PreWriteSnapshot,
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
        reservation: PreWriteReservation,
        snapshot: PreWriteSnapshot,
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
}
