use super::super::Cache;
use super::super::state::{
    CacheState, PrepareInsertResult, ReadBlockAction, ResidentTemp, SpilledDirty, TempLifecycle,
    TempOpKind, TempWriteReservation, WaitReason, WriteBlockAction,
};
use crate::block::TouchedBlock;
use crate::resident::{LoadState, QueueRef};
use crate::{AtIo, CacheError};

impl<R: AtIo + 'static> Cache<R> {
    pub(super) fn plan_read_touched_block(
        &self,
        state: &mut CacheState,
        touched: &TouchedBlock,
        buffer: &mut [u8],
        valid_len: usize,
    ) -> Result<ReadBlockAction, CacheError> {
        if self.should_wait_for_resident_temp_op(state, touched.block_index) {
            return Ok(ReadBlockAction::Wait(WaitReason::Generic));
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
            Some(LoadState::LoadingRemote) => Ok(ReadBlockAction::Wait(WaitReason::Generic)),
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
        state: &mut CacheState,
        touched: &TouchedBlock,
        data: &[u8],
        valid_len: usize,
    ) -> Result<WriteBlockAction, CacheError> {
        if self.should_wait_for_resident_temp_op(state, touched.block_index) {
            return Ok(WriteBlockAction::Wait(WaitReason::Generic));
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
            Some(LoadState::LoadingRemote) => Ok(WriteBlockAction::Wait(WaitReason::Generic)),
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
        state: &mut CacheState,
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
        state: &mut CacheState,
        block_index: u64,
        block_base: u64,
        patch_range: std::ops::Range<usize>,
        patch_slice: &[u8],
        valid_len: usize,
    ) -> Result<WriteBlockAction, CacheError> {
        if state.is_temp_installing(block_index) {
            return Ok(WriteBlockAction::Wait(WaitReason::Generic));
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
        state: &mut CacheState,
    ) -> Result<PrepareInsertResult, CacheError> {
        let victim_block_index = match state.resident.select_insert_victim() {
            Some(block_index) => block_index,
            None => return Ok(PrepareInsertResult::Reserved),
        };
        if state.has_any_temp_op(victim_block_index) {
            return Ok(PrepareInsertResult::Wait(WaitReason::Generic));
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

        if load_state != LoadState::Ready || has_pending_patches {
            return Ok(PrepareInsertResult::Wait(WaitReason::Generic));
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
                return Ok(PrepareInsertResult::Wait(WaitReason::DirtyEvictionTempSlot));
            }
            if state.temp_in_flight_count() >= self.config.temp_slots {
                return Ok(PrepareInsertResult::Wait(WaitReason::Generic));
            }
            let data = {
                let entry = state.resident.get(victim_block_index).ok_or(
                    CacheError::InvariantViolation(
                        "resident dirty victim missing during temp spill reservation",
                    ),
                )?;
                entry.data.to_vec()
            };
            let replaced = state
                .temp_catalog
                .active_temp_ops
                .insert(victim_block_index, TempOpKind::SnapshotWrite);
            debug_assert!(replaced.is_none());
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

        let evicted = state.resident.evict_block(victim_block_index)?.ok_or(
            CacheError::InvariantViolation(
                "resident temp-backed victim missing during spill eviction",
            ),
        )?;
        let removed_temp = state.temp_catalog.resident_temp.remove(&victim_block_index);
        debug_assert_eq!(
            removed_temp,
            Some(ResidentTemp {
                lifecycle: TempLifecycle::Alive
            })
        );
        let replaced = state.temp_catalog.spilled_dirty.insert(
            victim_block_index,
            SpilledDirty {
                valid_len: evicted.entry.state.valid_len,
                lifecycle: TempLifecycle::Alive,
                reader_count: 0,
            },
        );
        if replaced.is_some() {
            return Err(CacheError::InvariantViolation(
                "spilled dirty block already exists during spill eviction",
            ));
        }

        Ok(PrepareInsertResult::Reserved)
    }

    fn should_wait_for_resident_temp_op(&self, state: &CacheState, block_index: u64) -> bool {
        matches!(
            state.temp_catalog.active_temp_ops.get(&block_index),
            Some(TempOpKind::SnapshotWrite)
        )
    }

    fn try_begin_temp_read(&self, state: &mut CacheState, block_index: u64) -> Option<usize> {
        if state.has_snapshot_temp_write(block_index) {
            return None;
        }

        state.try_begin_spilled_dirty_reader(block_index)
    }

    fn try_begin_temp_install(&self, state: &mut CacheState, block_index: u64) -> Option<usize> {
        if state.is_temp_installing(block_index) {
            return None;
        }

        state.try_begin_spilled_dirty_install(block_index)
    }

    pub(super) fn record_resident_hit(
        &self,
        state: &mut CacheState,
        block_index: u64,
    ) -> Result<(), CacheError> {
        let queue_ref = match state.resident.get(block_index) {
            Some(entry) => entry.state.queue_ref,
            None => return Ok(()),
        };
        if matches!(queue_ref, QueueRef::Fifo(_)) {
            if let Some(victim_block_index) = state.resident.select_promotion_victim() {
                if state.has_resident_temp(victim_block_index)
                    || state.has_any_temp_op(victim_block_index)
                {
                    return Ok(());
                }
            }
        }

        let _ = state.resident.record_hit(block_index)?;
        Ok(())
    }
}
