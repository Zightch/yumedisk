use std::sync::MutexGuard;
#[cfg(any(test, feature = "test-hooks"))]
use std::time::Instant;

use super::super::Cache;
use super::super::state::{
    BlockLocalWaitReason, CacheRuntimeState, PrepareInsertResult, QueuedTempWrite,
    ReadBlockAction, SnapshotTempWriteMode, TempBudgetWaitReason, TempWriteReservation,
    WaitReason, WriteBlockAction,
};
use super::transitions;
use crate::pre_write::ranges;
use crate::resident::LoadState;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{HeavyIoKind, HeavyIoStage, HookPoint, WaitKind};
use crate::touched::TouchedBlock;
use crate::{AtIo, CacheError};

impl<R: AtIo + 'static> Cache<R> {
    pub(in crate::cache) fn read_touched_block(
        &self,
        touched: &TouchedBlock,
        buffer: &mut [u8],
        valid_len: usize,
    ) -> Result<(), CacheError> {
        let mut waiting_for_temp_slot = false;
        loop {
            let mut state = self.state.lock().unwrap();
            if state.stop_requested {
                Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                return Err(CacheError::Stopped);
            }
            let action = match self.plan_read_touched_block(&mut state, touched, buffer, valid_len)
            {
                Ok(action) => action,
                Err(error) => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    return Err(error);
                }
            };

            match action {
                ReadBlockAction::Copied => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    return Ok(());
                }
                ReadBlockAction::WriteDirtyVictimSnapshot(reservation) => {
                    self.write_snapshot_temp_foreground(
                        state,
                        &mut waiting_for_temp_slot,
                        reservation,
                    )?;
                }
                ReadBlockAction::Wait(reason) => {
                    self.wait_for_state_change(state, &mut waiting_for_temp_slot, reason)?;
                }
                ReadBlockAction::LoadRemote {
                    block_index,
                    block_base,
                } => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    let mut loaded_block = vec![0u8; valid_len];
                    let read_result = self.read_right_block(block_base, &mut loaded_block);

                    let mut state = self.state.lock().unwrap();
                    match read_result {
                        Ok(()) => {
                            transitions::finish_remote_load_success(
                                &mut state,
                                block_index,
                                loaded_block,
                            )?;
                            self.copy_ready_block(&state, touched, buffer)?;
                            drop(state);
                            self.notify_runtime_waiters();
                            return Ok(());
                        }
                        Err(read_error) => {
                            match transitions::finish_remote_load_failure(&mut state, block_index) {
                                Ok(()) => {
                                    drop(state);
                                    self.notify_runtime_waiters();
                                    return Err(read_error);
                                }
                                Err(rollback_error) => {
                                    drop(state);
                                    self.notify_runtime_waiters();
                                    return Err(rollback_error);
                                }
                            }
                        }
                    }
                }
                ReadBlockAction::LoadTemp { block_index } => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    let mut loaded_block = vec![0u8; valid_len];
                    let read_result = self.read_temp_block_foreground(block_index, &mut loaded_block);

                    let mut state = self.state.lock().unwrap();
                    let release_result = state.finish_spilled_dirty_reader(block_index);
                    match read_result {
                        Ok(()) => {
                            release_result?;
                            touched.copy_from_block(&loaded_block, buffer)?;
                            drop(state);
                            self.notify_runtime_waiters();
                            self.producer_changed.notify_one();
                            return Ok(());
                        }
                        Err(read_error) => {
                            let _ = release_result;
                            drop(state);
                            self.notify_runtime_waiters();
                            self.producer_changed.notify_one();
                            return Err(read_error);
                        }
                    }
                }
                ReadBlockAction::MaterializePreWrite {
                    reservation,
                    snapshot,
                } => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    let block_base = self.layout.block_base(reservation.block_index)?;
                    let materialize_result =
                        self.materialize_pre_write_snapshot(block_base, &snapshot);
                    let mut state = self.state.lock().unwrap();
                    match materialize_result {
                        Ok(materialized_block) => {
                            match self.prepare_resident_slot_for_insert(&mut state)? {
                                PrepareInsertResult::Reserved => {
                                    transitions::install_pre_write_block_to_resident(
                                        &mut state,
                                        &reservation,
                                        snapshot.valid_len,
                                        materialized_block,
                                        &snapshot.covered_ranges,
                                    )?;
                                    self.copy_ready_block(&state, touched, buffer)?;
                                    drop(state);
                                    self.notify_runtime_waiters();
                                    return Ok(());
                                }
                                PrepareInsertResult::WriteDirtyVictimSnapshot(victim) => {
                                    transitions::cancel_pre_write_reservation(
                                        &mut state,
                                        &reservation,
                                    )?;
                                    self.write_snapshot_temp_foreground(
                                        state,
                                        &mut waiting_for_temp_slot,
                                        victim,
                                    )?;
                                }
                                PrepareInsertResult::Wait(reason) => {
                                    transitions::cancel_pre_write_reservation(
                                        &mut state,
                                        &reservation,
                                    )?;
                                    self.wait_for_state_change(
                                        state,
                                        &mut waiting_for_temp_slot,
                                        reason,
                                    )?;
                                }
                            }
                        }
                        Err(error) => {
                            let cancel_result =
                                transitions::cancel_pre_write_reservation(&mut state, &reservation);
                            drop(state);
                            self.notify_runtime_waiters();
                            cancel_result?;
                            return Err(error);
                        }
                    }
                }
            }
        }
    }

    pub(in crate::cache) fn write_touched_block(
        &self,
        touched: &TouchedBlock,
        data: &[u8],
        valid_len: usize,
    ) -> Result<(), CacheError> {
        let mut waiting_for_temp_slot = false;
        loop {
            let mut state = self.state.lock().unwrap();
            if state.stop_requested {
                Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                return Err(CacheError::Stopped);
            }
            let action = match self.plan_write_touched_block(&mut state, touched, data, valid_len) {
                Ok(action) => action,
                Err(error) => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    return Err(error);
                }
            };

            match action {
                WriteBlockAction::Patched => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    return Ok(());
                }
                WriteBlockAction::WriteDirtyVictimSnapshot(reservation) => {
                    self.write_snapshot_temp_foreground(
                        state,
                        &mut waiting_for_temp_slot,
                        reservation,
                    )?;
                }
                WriteBlockAction::Wait(reason) => {
                    self.wait_for_state_change(state, &mut waiting_for_temp_slot, reason)?;
                }
                WriteBlockAction::LoadRemote {
                    block_index,
                    block_base,
                } => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    let mut loaded_block = vec![0u8; valid_len];
                    let read_result = self.read_right_block(block_base, &mut loaded_block);

                    let mut state = self.state.lock().unwrap();
                    match read_result {
                        Ok(()) => {
                            transitions::finish_remote_load_success(
                                &mut state,
                                block_index,
                                loaded_block,
                            )?;
                            drop(state);
                            self.notify_runtime_waiters();
                            return Ok(());
                        }
                        Err(read_error) => {
                            match transitions::finish_remote_load_failure(&mut state, block_index) {
                                Ok(()) => {
                                    drop(state);
                                    self.notify_runtime_waiters();
                                    return Err(read_error);
                                }
                                Err(rollback_error) => {
                                    drop(state);
                                    self.notify_runtime_waiters();
                                    return Err(rollback_error);
                                }
                            }
                        }
                    }
                }
                WriteBlockAction::LoadTempForInstall { block_index } => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    let mut loaded_block = vec![0u8; valid_len];
                    let read_result = self.read_temp_block_foreground(block_index, &mut loaded_block);

                    let mut state = self.state.lock().unwrap();
                    let release_result = state.finish_spilled_dirty_reader(block_index);
                    match read_result {
                        Ok(()) => {
                            release_result?;
                            drop(state);
                            let install_result = self.install_temp_block_and_patch(
                                touched,
                                data,
                                block_index,
                                loaded_block,
                                valid_len,
                            );
                            let mut state = self.state.lock().unwrap();
                            state.finish_temp_install(block_index);
                            let result = install_result;
                            drop(state);
                            self.notify_runtime_waiters();
                            self.producer_changed.notify_one();
                            result?;
                            return Ok(());
                        }
                        Err(read_error) => {
                            let _ = release_result;
                            state.finish_temp_install(block_index);
                            drop(state);
                            self.notify_runtime_waiters();
                            self.producer_changed.notify_one();
                            return Err(read_error);
                        }
                    }
                }
                WriteBlockAction::PreWritePatched => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    self.notify_runtime_waiters();
                    return Ok(());
                }
                WriteBlockAction::PromotePreWriteToTemp {
                    reservation,
                    snapshot,
                } => {
                    self.drain_pre_write_to_temp_foreground(
                        state,
                        &mut waiting_for_temp_slot,
                        &reservation,
                        &snapshot,
                        true,
                    )?;
                    return Ok(());
                }
                WriteBlockAction::DrainOldestPreWriteAndRetry {
                    reservation,
                    snapshot,
                } => {
                    self.drain_pre_write_to_temp_foreground(
                        state,
                        &mut waiting_for_temp_slot,
                        &reservation,
                        &snapshot,
                        false,
                    )?;
                    continue;
                }
            }
        }
    }

    fn install_temp_block_and_patch(
        &self,
        touched: &TouchedBlock,
        data: &[u8],
        block_index: u64,
        loaded_block: Vec<u8>,
        valid_len: usize,
    ) -> Result<(), CacheError> {
        let mut waiting_for_temp_slot = false;
        let mut loaded_block = Some(loaded_block);
        loop {
            let mut state = self.state.lock().unwrap();
            if state.stop_requested {
                Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                return Err(CacheError::Stopped);
            }

            match state
                .resident
                .get(block_index)
                .map(|entry| entry.state.load_state)
            {
                Some(LoadState::Ready) => {
                    let patch_slice = self.patch_slice(touched, data)?;
                    state.resident.patch_ready_block(
                        block_index,
                        touched.block_range(),
                        patch_slice,
                    )?;
                    self.record_resident_hit(&mut state, block_index)?;
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    self.notify_runtime_waiters();
                    return Ok(());
                }
                Some(LoadState::LoadingRemote) => {
                    self.wait_for_state_change(
                        state,
                        &mut waiting_for_temp_slot,
                        WaitReason::BlockLocal(BlockLocalWaitReason::RemoteLoadInProgress),
                    )?;
                    continue;
                }
                None => {}
            }

            match self.prepare_resident_slot_for_insert(&mut state)? {
                PrepareInsertResult::Reserved => {
                    transitions::install_temp_block_to_resident(
                        &mut state,
                        block_index,
                        loaded_block.take().ok_or(CacheError::InvariantViolation(
                            "temp install buffer missing before resident insert",
                        ))?,
                        valid_len,
                    )?;
                }
                PrepareInsertResult::WriteDirtyVictimSnapshot(reservation) => {
                    self.write_snapshot_temp_foreground(
                        state,
                        &mut waiting_for_temp_slot,
                        reservation,
                    )?;
                    continue;
                }
                PrepareInsertResult::Wait(reason) => {
                    self.wait_for_state_change(state, &mut waiting_for_temp_slot, reason)?;
                    continue;
                }
            }

            let patch_slice = self.patch_slice(touched, data)?;
            state
                .resident
                .patch_ready_block(block_index, touched.block_range(), patch_slice)?;
            self.record_resident_hit(&mut state, block_index)?;
            Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
            drop(state);
            self.notify_runtime_waiters();
            return Ok(());
        }
    }

    fn wait_for_state_change(
        &self,
        mut state: MutexGuard<'_, CacheRuntimeState>,
        waiting_for_temp_slot: &mut bool,
        reason: WaitReason,
    ) -> Result<(), CacheError> {
        match reason {
            WaitReason::TempBudget(TempBudgetWaitReason::DirtyEvictionSlotsFull) => {
                if !*waiting_for_temp_slot {
                    state.begin_foreground_dirty_eviction_waiter();
                    *waiting_for_temp_slot = true;
                }
            }
            WaitReason::BlockLocal(_) | WaitReason::ResidentAdmission(_) => {
                Self::release_foreground_dirty_waiter(&mut state, waiting_for_temp_slot)?;
            }
        }

        #[cfg(any(test, feature = "test-hooks"))]
        let wait_started_at = Instant::now();
        state = match reason {
            WaitReason::TempBudget(TempBudgetWaitReason::DirtyEvictionSlotsFull) => {
                self.temp_budget_changed.wait(state).unwrap()
            }
            WaitReason::BlockLocal(_) => self.block_local_changed.wait(state).unwrap(),
            WaitReason::ResidentAdmission(_) => {
                self.resident_admission_changed.wait(state).unwrap()
            }
        };
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps.waits().record(
            match reason {
                WaitReason::TempBudget(TempBudgetWaitReason::DirtyEvictionSlotsFull) => {
                    WaitKind::TempSlot
                }
                WaitReason::BlockLocal(_) => WaitKind::BlockLocal,
                WaitReason::ResidentAdmission(_) => WaitKind::ResidentAdmission,
            },
            wait_started_at.elapsed(),
        );
        if state.stop_requested {
            Self::release_foreground_dirty_waiter(&mut state, waiting_for_temp_slot)?;
            return Err(CacheError::Stopped);
        }

        Ok(())
    }

    fn release_foreground_dirty_waiter(
        state: &mut CacheRuntimeState,
        waiting_for_temp_slot: &mut bool,
    ) -> Result<(), CacheError> {
        if !*waiting_for_temp_slot {
            return Ok(());
        }
        state.release_foreground_dirty_eviction_waiter()?;
        *waiting_for_temp_slot = false;
        Ok(())
    }

    fn materialize_pre_write_snapshot(
        &self,
        block_base: u64,
        snapshot: &crate::pre_write::PreWriteSnapshot,
    ) -> Result<Vec<u8>, CacheError> {
        let mut block = if snapshot.covered_ranges.len() == 1
            && snapshot.covered_ranges[0].start == 0
            && snapshot.covered_ranges[0].end == snapshot.data.len()
        {
            snapshot.data.clone()
        } else {
            let mut block = vec![0u8; snapshot.data.len()];
            self.read_right_block(block_base, &mut block)?;
            ranges::overlay_ranges(&snapshot.data, &snapshot.covered_ranges, &mut block)?;
            block
        };
        block.truncate(snapshot.valid_len);
        Ok(block)
    }

    fn write_snapshot_temp_foreground(
        &self,
        mut state: MutexGuard<'_, CacheRuntimeState>,
        waiting_for_temp_slot: &mut bool,
        reservation: TempWriteReservation,
    ) -> Result<(), CacheError> {
        let queued = QueuedTempWrite {
            reservation,
            mode: SnapshotTempWriteMode::ForegroundDirtyVictimEvict,
        };
        Self::release_foreground_dirty_waiter(&mut state, waiting_for_temp_slot)?;
        drop(state);

        #[cfg(any(test, feature = "test-hooks"))]
        let started_at = Instant::now();
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps
            .hooks()
            .reach_gate(HookPoint::BeforeDirtyVictimSpillTempWrite);
        let write_result = self
            .deps
            .temp()
            .write_block(queued.reservation.block_index, &queued.reservation.data);
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps.heavy_io().record(
            HeavyIoStage::Foreground,
            HeavyIoKind::TempWrite,
            queued.reservation.data.len(),
            started_at.elapsed(),
        );
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps
            .hooks()
            .reach_gate(HookPoint::AfterDirtyVictimSpillTempWrite);

        let write_succeeded = write_result.is_ok();
        let mut state = self.state.lock().unwrap();
        transitions::finish_snapshot_temp_write(
            &mut state,
            &queued,
            write_succeeded,
            #[cfg(any(test, feature = "test-hooks"))]
            self.deps.temp_concurrency(),
        )?;
        drop(state);
        self.notify_runtime_waiters();
        self.temp_budget_changed.notify_one();
        self.producer_changed.notify_one();
        if write_succeeded {
            self.send_changed.notify_one();
        }

        write_result
    }

    fn drain_pre_write_to_temp_foreground(
        &self,
        mut state: MutexGuard<'_, CacheRuntimeState>,
        waiting_for_temp_slot: &mut bool,
        reservation: &crate::pre_write::PreWriteReservation,
        snapshot: &crate::pre_write::PreWriteSnapshot,
        allow_deferred_failure: bool,
    ) -> Result<(), CacheError> {
        Self::release_foreground_dirty_waiter(&mut state, waiting_for_temp_slot)?;
        drop(state);

        let materialize_result = self
            .layout
            .block_base(reservation.block_index)
            .and_then(|block_base| self.materialize_pre_write_snapshot(block_base, snapshot));
        let materialized_block = match materialize_result {
            Ok(block) => block,
            Err(error) => {
                let mut state = self.state.lock().unwrap();
                transitions::cancel_pre_write_temp_write(
                    &mut state,
                    reservation,
                    #[cfg(any(test, feature = "test-hooks"))]
                    self.deps.temp_concurrency(),
                )?;
                drop(state);
                self.notify_runtime_waiters();
                self.temp_budget_changed.notify_one();
                self.producer_changed.notify_one();
                if allow_deferred_failure {
                    return Ok(());
                }
                return Err(error);
            }
        };

        #[cfg(any(test, feature = "test-hooks"))]
        let started_at = Instant::now();
        let write_result = self
            .deps
            .temp()
            .write_block(reservation.block_index, &materialized_block);
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps.heavy_io().record(
            HeavyIoStage::Foreground,
            HeavyIoKind::TempWrite,
            materialized_block.len(),
            started_at.elapsed(),
        );

        let write_succeeded = write_result.is_ok();
        let mut state = self.state.lock().unwrap();
        transitions::finish_pre_write_temp_write(
            &mut state,
            reservation,
            snapshot.valid_len,
            write_succeeded,
            #[cfg(any(test, feature = "test-hooks"))]
            self.deps.temp_concurrency(),
        )?;
        drop(state);
        self.notify_runtime_waiters();
        self.temp_budget_changed.notify_one();
        self.producer_changed.notify_one();
        if write_succeeded {
            self.send_changed.notify_one();
        }

        if allow_deferred_failure {
            return Ok(());
        }
        write_result
    }
}
