use super::super::Cache;
use super::super::state::{
    BlockLocalWaitReason, CacheRuntimeState, PrepareInsertResult, ReadBlockAction,
    ResidentAdmissionWaitReason, TempBudgetWaitReason, TempWriteReservation, WaitReason,
    WriteBlockAction,
};
use super::transitions;
use crate::resident::{LoadState, QueueRef};
use crate::touched::TouchedBlock;
use crate::{AtIo, CacheError};

impl<R: AtIo + 'static> Cache<R> {
    pub(super) fn plan_read_touched_block(
        &self,
        state: &mut CacheRuntimeState,
        touched: &TouchedBlock,
        buffer: &mut [u8],
        valid_len: usize,
    ) -> Result<ReadBlockAction, CacheError> {
        if let Some(reason) = self.block_local_wait_reason(state, touched.block_index) {
            return Ok(ReadBlockAction::Wait(WaitReason::BlockLocal(reason)));
        }
        match state
            .resident
            .get(touched.block_index)
            .map(|entry| entry.state.load_state)
        {
            Some(LoadState::Ready) => {
                self.copy_ready_block(state, touched, buffer)?;
                self.record_resident_hit(state, touched.block_index)?;
                Ok(ReadBlockAction::Copied)
            }
            Some(LoadState::LoadingRemote) => Ok(ReadBlockAction::Wait(WaitReason::BlockLocal(
                BlockLocalWaitReason::RemoteLoadInProgress,
            ))),
            None => {
                if self
                    .try_begin_temp_read(state, touched.block_index)
                    .is_some()
                {
                    return Ok(ReadBlockAction::LoadTemp {
                        block_index: touched.block_index,
                    });
                }

                self.prepare_read_miss(state, touched.block_index, touched.block_base, valid_len)
            }
        }
    }

    pub(super) fn plan_write_touched_block(
        &self,
        state: &mut CacheRuntimeState,
        touched: &TouchedBlock,
        data: &[u8],
        valid_len: usize,
    ) -> Result<WriteBlockAction, CacheError> {
        if let Some(reason) = self.block_local_wait_reason(state, touched.block_index) {
            return Ok(WriteBlockAction::Wait(WaitReason::BlockLocal(reason)));
        }
        let patch_slice = self.patch_slice(touched, data)?;
        match state
            .resident
            .get(touched.block_index)
            .map(|entry| entry.state.load_state)
        {
            Some(LoadState::Ready) => {
                state.resident.patch_ready_block(
                    touched.block_index,
                    touched.block_range(),
                    patch_slice,
                )?;
                self.record_resident_hit(state, touched.block_index)?;
                Ok(WriteBlockAction::Patched)
            }
            Some(LoadState::LoadingRemote) => Ok(WriteBlockAction::Wait(WaitReason::BlockLocal(
                BlockLocalWaitReason::RemoteLoadInProgress,
            ))),
            None => self.prepare_write_miss(
                state,
                touched.block_index,
                touched.block_base,
                touched.block_range(),
                patch_slice,
                valid_len,
            ),
        }
    }

    fn prepare_read_miss(
        &self,
        state: &mut CacheRuntimeState,
        block_index: u64,
        block_base: u64,
        valid_len: usize,
    ) -> Result<ReadBlockAction, CacheError> {
        if self.try_begin_temp_read(state, block_index).is_some() {
            return Ok(ReadBlockAction::LoadTemp { block_index });
        }

        match self.prepare_resident_slot_for_insert(state)? {
            PrepareInsertResult::Reserved => {
                state.resident.insert_loading_placeholder(
                    block_index,
                    valid_len,
                    LoadState::LoadingRemote,
                )?;
                Ok(ReadBlockAction::LoadRemote {
                    block_index,
                    block_base,
                })
            }
            PrepareInsertResult::WriteDirtyVictimSnapshot(reservation) => {
                Ok(ReadBlockAction::WriteDirtyVictimSnapshot(reservation))
            }
            PrepareInsertResult::Wait(reason) => Ok(ReadBlockAction::Wait(reason)),
        }
    }

    fn prepare_write_miss(
        &self,
        state: &mut CacheRuntimeState,
        block_index: u64,
        block_base: u64,
        patch_range: std::ops::Range<usize>,
        patch_slice: &[u8],
        valid_len: usize,
    ) -> Result<WriteBlockAction, CacheError> {
        if state.is_temp_installing(block_index) {
            return Ok(WriteBlockAction::Wait(WaitReason::BlockLocal(
                BlockLocalWaitReason::TempInstallInProgress,
            )));
        }

        if self.try_begin_temp_install(state, block_index).is_some() {
            return Ok(WriteBlockAction::LoadTempForInstall { block_index });
        }

        match self.prepare_resident_slot_for_insert(state)? {
            PrepareInsertResult::Reserved => {
                state.resident.insert_loading_placeholder(
                    block_index,
                    valid_len,
                    LoadState::LoadingRemote,
                )?;
                state
                    .resident
                    .enqueue_pending_patch(block_index, patch_range, patch_slice)?;
                Ok(WriteBlockAction::LoadRemote {
                    block_index,
                    block_base,
                })
            }
            PrepareInsertResult::WriteDirtyVictimSnapshot(reservation) => {
                Ok(WriteBlockAction::WriteDirtyVictimSnapshot(reservation))
            }
            PrepareInsertResult::Wait(reason) => Ok(WriteBlockAction::Wait(reason)),
        }
    }

    pub(super) fn prepare_resident_slot_for_insert(
        &self,
        state: &mut CacheRuntimeState,
    ) -> Result<PrepareInsertResult, CacheError> {
        let victim_block_index = match state.resident.select_insert_victim() {
            Some(block_index) => block_index,
            None => return Ok(PrepareInsertResult::Reserved),
        };
        if state.resident_admission_blocked_by_temp_op(victim_block_index) {
            return Ok(PrepareInsertResult::Wait(WaitReason::ResidentAdmission(
                ResidentAdmissionWaitReason::VictimTempOpInProgress,
            )));
        }
        let (load_state, has_dirty_ranges, has_pending_patches) =
            {
                let entry = state.resident.get(victim_block_index).ok_or(
                    CacheError::InvariantViolation(
                        "resident victim missing during insert preparation",
                    ),
                )?;
                (
                    entry.state.load_state,
                    !entry.state.dirty_ranges.is_empty(),
                    !entry.state.pending_patches.is_empty(),
                )
            };
        let has_resident_temp = state.has_resident_temp(victim_block_index);

        if load_state != LoadState::Ready {
            return Ok(PrepareInsertResult::Wait(WaitReason::ResidentAdmission(
                ResidentAdmissionWaitReason::VictimNotReady,
            )));
        }
        if has_pending_patches {
            return Ok(PrepareInsertResult::Wait(WaitReason::ResidentAdmission(
                ResidentAdmissionWaitReason::VictimHasPendingPatches,
            )));
        }

        if !has_dirty_ranges && !has_resident_temp {
            let _ = state.resident.evict_block(victim_block_index)?.ok_or(
                CacheError::InvariantViolation(
                    "resident clean victim missing during insert eviction",
                ),
            )?;
            return Ok(PrepareInsertResult::Reserved);
        }

        if has_dirty_ranges {
            if !has_resident_temp && state.temp_live_count() >= self.config.temp_slots {
                return Ok(PrepareInsertResult::Wait(WaitReason::TempBudget(
                    TempBudgetWaitReason::DirtyEvictionSlotsFull,
                )));
            }
            if state.temp_in_flight_count() >= self.config.temp_slots {
                return Ok(PrepareInsertResult::Wait(WaitReason::TempBudget(
                    TempBudgetWaitReason::TempIoSlotsFull,
                )));
            }
            let data = {
                let entry = state.resident.get(victim_block_index).ok_or(
                    CacheError::InvariantViolation(
                        "resident dirty victim missing during temp spill reservation",
                    ),
                )?;
                entry.data.to_vec()
            };
            state.reserve_snapshot_temp_write(victim_block_index);
            #[cfg(any(test, feature = "test-hooks"))]
            {
                self.deps
                    .temp_concurrency()
                    .record_in_flight(state.temp_in_flight_count());
                self.deps
                    .temp_concurrency()
                    .record_live(state.temp_live_count());
            }
            return Ok(PrepareInsertResult::WriteDirtyVictimSnapshot(
                TempWriteReservation {
                    block_index: victim_block_index,
                    data,
                },
            ));
        }

        transitions::spill_resident_temp_victim(state, victim_block_index)?;

        Ok(PrepareInsertResult::Reserved)
    }

    fn block_local_wait_reason(
        &self,
        state: &CacheRuntimeState,
        block_index: u64,
    ) -> Option<BlockLocalWaitReason> {
        if state.has_snapshot_temp_write(block_index) {
            return Some(BlockLocalWaitReason::SnapshotWriteInProgress);
        }

        None
    }

    fn try_begin_temp_read(
        &self,
        state: &mut CacheRuntimeState,
        block_index: u64,
    ) -> Option<usize> {
        if state.has_snapshot_temp_write(block_index) {
            return None;
        }

        state.try_begin_spilled_dirty_reader(block_index)
    }

    fn try_begin_temp_install(
        &self,
        state: &mut CacheRuntimeState,
        block_index: u64,
    ) -> Option<usize> {
        if state.is_temp_installing(block_index) {
            return None;
        }

        state.try_begin_spilled_dirty_install(block_index)
    }

    pub(super) fn record_resident_hit(
        &self,
        state: &mut CacheRuntimeState,
        block_index: u64,
    ) -> Result<(), CacheError> {
        let queue_ref = match state.resident.get(block_index) {
            Some(entry) => entry.state.queue_ref,
            None => return Ok(()),
        };
        if matches!(queue_ref, QueueRef::Fifo(_)) {
            if let Some(victim_block_index) = state.resident.select_promotion_victim() {
                if state.resident_promotion_blocked_by_temp_state(victim_block_index) {
                    return Ok(());
                }
            }
        }

        let _ = state.resident.record_hit(block_index)?;
        Ok(())
    }
}
