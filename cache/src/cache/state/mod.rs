mod actions;

use std::collections::HashSet;

pub(super) use actions::{
    BlockLocalWaitReason, PrepareInsertResult, ReadBlockAction, ResidentAdmissionWaitReason,
    WaitReason, WriteBlockAction,
};

use crate::flush::FlushState;
use crate::resident::TwoQueueResident;
use crate::{CacheActivitySnapshot, CacheError};

#[derive(Debug)]
pub(super) struct CacheRuntimeState {
    pub(super) resident: TwoQueueResident,
    /// 唯一脏数据层：所有尚未写远端的字节、TTL、容量和远端写出口。
    pub(super) flush: FlushState,
    pub(super) force_flush_requested: bool,
    pub(super) stop_requested: bool,
}

impl CacheRuntimeState {
    pub(super) fn new(resident: TwoQueueResident) -> Self {
        Self {
            resident,
            flush: FlushState::default(),
            force_flush_requested: false,
            stop_requested: false,
        }
    }

    pub(super) fn activity_snapshot(&self, block_size: u64) -> CacheActivitySnapshot {
        let mut dirty_blocks = HashSet::new();
        dirty_blocks.extend(self.resident.dirty_block_indices());
        dirty_blocks.extend(self.flush.covered_blocks(block_size));

        CacheActivitySnapshot {
            dirty_block_count: dirty_blocks.len(),
            flush_inflight_range_count: self.flush.inflight_range_count(),
        }
    }

    pub(super) fn is_quiescent(&self) -> bool {
        if self.stop_requested || !self.flush.is_idle() {
            return false;
        }

        self.resident.is_quiescent()
    }

    pub(super) fn ensure_running(&self) -> Result<(), CacheError> {
        if self.stop_requested {
            return Err(CacheError::Stopped);
        }
        Ok(())
    }
}
