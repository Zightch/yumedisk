use super::super::Cache;
use super::super::state::{
    BlockLocalWaitReason, CacheRuntimeState, PrepareInsertResult, ReadBlockAction,
    ResidentAdmissionWaitReason, WaitReason, WriteBlockAction,
};
use crate::pre_write::{MergeOrCreateResult, PreWriteFlushCause};
use crate::resident::LoadState;
use crate::touched::TouchedBlock;
use crate::{AtIo, CacheError};
use std::time::Instant;

impl<R: AtIo + 'static> Cache<R> {
    pub(super) fn plan_read_touched_block(
        &self,
        state: &mut CacheRuntimeState,
        touched: &TouchedBlock,
        buffer: &mut [u8],
        valid_len: usize,
        read_len: usize,
    ) -> Result<ReadBlockAction, CacheError> {
        if state
            .pre_write
            .lookup(touched.block_index)
            .is_some_and(|lookup| lookup.has_reservation)
        {
            return Ok(ReadBlockAction::Wait(WaitReason::BlockLocal(
                BlockLocalWaitReason::PreWriteReservationInProgress,
            )));
        }

        match state
            .resident
            .get(touched.block_index)
            .map(|entry| entry.state.load_state)
        {
            Some(LoadState::Ready) => {
                Self::copy_ready_block(state, touched, buffer)?;
                Self::record_resident_hit_locked(state, touched.block_index)?;
                Ok(ReadBlockAction::Copied)
            }
            Some(LoadState::LoadingRemote) => Ok(ReadBlockAction::Wait(WaitReason::BlockLocal(
                BlockLocalWaitReason::RemoteLoadInProgress,
            ))),
            None => {
                if state.pre_write.lookup(touched.block_index).is_some() {
                    return self.try_begin_pre_write_read(state, touched.block_index, valid_len);
                }
                if state
                    .flush
                    .block_has_data(touched.block_base, self.layout.block_size_usize()?)
                {
                    return Ok(ReadBlockAction::LoadFlush {
                        block_index: touched.block_index,
                    });
                }

                self.prepare_read_miss(
                    state,
                    touched.block_index,
                    touched.block_base,
                    valid_len,
                    read_len,
                )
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
        if state
            .pre_write
            .lookup(touched.block_index)
            .is_some_and(|lookup| lookup.has_reservation)
        {
            return Ok(WriteBlockAction::Wait(WaitReason::BlockLocal(
                BlockLocalWaitReason::PreWriteReservationInProgress,
            )));
        }

        let patch_slice = Self::patch_slice(touched, data)?;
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
                Self::record_resident_hit_locked(state, touched.block_index)?;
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
        read_len: usize,
    ) -> Result<ReadBlockAction, CacheError> {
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
                    read_len,
                })
            }
            PrepareInsertResult::FlushDirtyVictim { block_index } => {
                Ok(ReadBlockAction::FlushDirtyVictim { block_index })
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
        // flush 覆盖该块时，先把最新块装进 resident 再 patch；否则 pre_write
        // 只会记住本次写，后续读不到 flush 里的其他字节。
        if state.pre_write.lookup(block_index).is_none()
            && state
                .flush
                .block_has_data(block_base, self.layout.block_size_usize()?)
        {
            return match self.prepare_resident_slot_for_insert(state)? {
                PrepareInsertResult::Reserved => {
                    state.resident.insert_loading_placeholder(
                        block_index,
                        valid_len,
                        LoadState::LoadingRemote,
                    )?;
                    state
                        .resident
                        .enqueue_pending_patch(block_index, patch_range, patch_slice)?;
                    Ok(WriteBlockAction::LoadFlushForInstall { block_index })
                }
                PrepareInsertResult::FlushDirtyVictim { block_index } => {
                    Ok(WriteBlockAction::FlushDirtyVictim { block_index })
                }
                PrepareInsertResult::Wait(reason) => Ok(WriteBlockAction::Wait(reason)),
            };
        }

        let merge_result = state.pre_write.merge_or_create(
            block_index,
            valid_len,
            patch_range.clone(),
            patch_slice,
            Instant::now(),
        )?;
        match merge_result {
            MergeOrCreateResult::Merged {
                became_full_block: false,
                ..
            } => return Ok(WriteBlockAction::PreWritePatched),
            MergeOrCreateResult::Merged {
                became_full_block: true,
                ..
            } => {
                let (reservation, snapshot) = state
                    .pre_write
                    .reserve_flush_submit(block_index, PreWriteFlushCause::FullPromote)?
                    .ok_or(CacheError::InvariantViolation(
                        "pre_write full promote reservation missing after merge",
                    ))?;
                return Ok(WriteBlockAction::SubmitPreWrite {
                    reservation,
                    snapshot,
                    retry_after: false,
                });
            }
            MergeOrCreateResult::Full => {}
        }

        let oldest_block_index = state
            .pre_write
            .select_reclaim_candidates()
            .into_iter()
            .find(|candidate| {
                state
                    .pre_write
                    .lookup(*candidate)
                    .is_some_and(|lookup| !lookup.has_reservation)
            });
        let Some(oldest_block_index) = oldest_block_index else {
            return Ok(WriteBlockAction::Wait(WaitReason::BlockLocal(
                BlockLocalWaitReason::PreWriteReservationInProgress,
            )));
        };
        let (reservation, snapshot) = state
            .pre_write
            .reserve_flush_submit(
                oldest_block_index,
                PreWriteFlushCause::ForegroundCapacityPressure,
            )?
            .ok_or(CacheError::InvariantViolation(
                "pre_write reclaim reservation missing after selection",
            ))?;
        Ok(WriteBlockAction::SubmitPreWrite {
            reservation,
            snapshot,
            retry_after: true,
        })
    }

    pub(super) fn prepare_resident_slot_for_insert(
        &self,
        state: &mut CacheRuntimeState,
    ) -> Result<PrepareInsertResult, CacheError> {
        let victim_block_index = match state.resident.select_insert_victim() {
            Some(block_index) => block_index,
            None => return Ok(PrepareInsertResult::Reserved),
        };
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

        if has_dirty_ranges {
            return Ok(PrepareInsertResult::FlushDirtyVictim {
                block_index: victim_block_index,
            });
        }

        let _ = state.resident.evict_block(victim_block_index)?.ok_or(
            CacheError::InvariantViolation("resident clean victim missing during insert eviction"),
        )?;
        Ok(PrepareInsertResult::Reserved)
    }

    fn try_begin_pre_write_read(
        &self,
        state: &mut CacheRuntimeState,
        block_index: u64,
        valid_len: usize,
    ) -> Result<ReadBlockAction, CacheError> {
        if state
            .pre_write
            .lookup(block_index)
            .is_some_and(|lookup| lookup.has_reservation)
        {
            return Ok(ReadBlockAction::Wait(WaitReason::BlockLocal(
                BlockLocalWaitReason::PreWriteReservationInProgress,
            )));
        }
        match self.prepare_resident_slot_for_insert(state)? {
            PrepareInsertResult::Reserved => {
                state.resident.insert_loading_placeholder(
                    block_index,
                    valid_len,
                    LoadState::LoadingRemote,
                )?;
            }
            PrepareInsertResult::FlushDirtyVictim { block_index } => {
                return Ok(ReadBlockAction::FlushDirtyVictim { block_index });
            }
            PrepareInsertResult::Wait(reason) => {
                return Ok(ReadBlockAction::Wait(reason));
            }
        }
        let reserved = state.pre_write.reserve_read_materialize(block_index)?;
        let Some((reservation, snapshot)) = reserved else {
            super::transitions::finish_remote_load_failure(state, block_index)?;
            return Ok(ReadBlockAction::Wait(WaitReason::BlockLocal(
                BlockLocalWaitReason::PreWriteReservationInProgress,
            )));
        };
        Ok(ReadBlockAction::MaterializePreWrite {
            reservation,
            snapshot,
        })
    }
}
