mod actions;

use std::collections::HashSet;

pub(super) use actions::{
    BlockLocalWaitReason, PrepareInsertResult, ReadBlockAction, ResidentAdmissionWaitReason,
    WaitReason, WriteBlockAction,
};

use crate::flush::FlushState;
use crate::pre_write::PreWriteCatalog;
use crate::resident::TwoQueueResident;
use crate::{CacheActivitySnapshot, CacheError};

#[derive(Debug)]
pub(super) struct CacheRuntimeState {
    pub(super) resident: TwoQueueResident,
    pub(super) pre_write: PreWriteCatalog,
    pub(super) flush: FlushState,
    pub(super) force_flush_requested: bool,
    pub(super) stop_requested: bool,
}

impl CacheRuntimeState {
    pub(super) fn new(resident: TwoQueueResident, pre_write: PreWriteCatalog) -> Self {
        Self {
            resident,
            pre_write,
            flush: FlushState::default(),
            force_flush_requested: false,
            stop_requested: false,
        }
    }

    pub(super) fn activity_snapshot(&self, block_size: u64) -> CacheActivitySnapshot {
        let mut dirty_blocks = HashSet::new();
        dirty_blocks.extend(self.resident.dirty_block_indices());
        dirty_blocks.extend(self.flush.covered_blocks(block_size));
        dirty_blocks.extend(self.pre_write.block_indices());

        CacheActivitySnapshot {
            dirty_block_count: dirty_blocks.len(),
            flush_inflight_range_count: self.flush.inflight_range_count(),
            pre_write_count: self.pre_write.len(),
        }
    }

    pub(super) fn is_quiescent(&self) -> bool {
        if self.stop_requested || !self.pre_write.is_quiescent() || !self.flush.is_idle() {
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
