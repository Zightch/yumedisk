use super::super::Cache;
use super::super::state::{
    BlockLocalWaitReason, CacheRuntimeState, PrepareInsertResult, ReadBlockAction,
    ResidentAdmissionWaitReason, WaitReason, WriteBlockAction,
};
use crate::AtIo;
use crate::CacheError;
use crate::flush::FlushPolicy;
use crate::resident::LoadState;
use crate::touched::TouchedBlock;

impl<R: AtIo + 'static> Cache<R> {
    pub(super) fn plan_read_touched_block(
        &self,
        state: &mut CacheRuntimeState,
        touched: &TouchedBlock,
        buffer: &mut [u8],
        valid_len: usize,
    ) -> Result<ReadBlockAction, CacheError> {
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
                )
            }
        }
    }

    pub(super) fn plan_write_touched_block(
        &self,
        state: &mut CacheRuntimeState,
        touched: &TouchedBlock,
        data: &[u8],
    ) -> Result<WriteBlockAction, CacheError> {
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
            None => {
                // resident miss 不读远端、不做 RMW：本次写的实际字节直接进 flush，
                // 与同块已有的 flush 范围合并，读时再由 flush 补缺口。
                let block_size = self.layout.block_size_usize()?;
                let range = touched.block_range();
                let policy = if range.start == 0 && range.end == block_size {
                    FlushPolicy::Immediate
                } else {
                    FlushPolicy::Hold {
                        ttl: self.config.flush_merge_ttl,
                    }
                };
                Ok(WriteBlockAction::SubmitFlush {
                    block_base: touched.block_base,
                    range,
                    policy,
                })
            }
        }
    }

    fn prepare_read_miss(
        &self,
        state: &mut CacheRuntimeState,
        block_index: u64,
        block_base: u64,
        valid_len: usize,
    ) -> Result<ReadBlockAction, CacheError> {
        match self.prepare_resident_slot_for_insert(state)? {
            PrepareInsertResult::Reserved => {
                state.resident.insert_loading_placeholder(
                    block_index,
                    valid_len,
                    LoadState::LoadingRemote,
                )?;
                // 只有真正要发远端读时才推进预取爬坡。
                let read_len = self.readahead_window(block_base, self.layout.block_size_usize()?);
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

    pub(super) fn prepare_resident_slot_for_insert(
        &self,
        state: &mut CacheRuntimeState,
    ) -> Result<PrepareInsertResult, CacheError> {
        let victim_block_index = match state.resident.select_insert_victim() {
            Some(block_index) => block_index,
            None => return Ok(PrepareInsertResult::Reserved),
        };
        let (load_state, has_dirty_ranges, has_pending_patches) = {
            let entry = state
                .resident
                .get(victim_block_index)
                .ok_or(CacheError::InvariantViolation(
                    "resident victim missing during insert preparation",
                ))?;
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
}
