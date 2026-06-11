use std::collections::HashMap;

use crate::CacheActivitySnapshot;
use crate::resident::TwoQueueResident;

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) enum ReadBlockAction {
    Copied,
    LoadRemote { block_index: u64, block_base: u64 },
    WriteDirtyVictimSnapshot(TempWriteReservation),
    Wait(WaitReason),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) enum WriteBlockAction {
    Patched,
    LoadRemote { block_index: u64, block_base: u64 },
    WriteDirtyVictimSnapshot(TempWriteReservation),
    Wait(WaitReason),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum WaitReason {
    Generic,
    DirtyEvictionTempSlot,
    SpilledDirtyFlush,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) struct SpilledDirty {
    pub(super) valid_len: usize,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) struct ResidentTemp;

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) struct TempWriteReservation {
    pub(super) block_index: u64,
    pub(super) data: Vec<u8>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) enum PrepareInsertResult {
    Reserved,
    WriteDirtyVictimSnapshot(TempWriteReservation),
    Wait(WaitReason),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) enum WorkerAction {
    SnapshotTempWrite(TempWriteReservation),
    FlushTemp { block_index: u64, block_base: u64 },
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum TempOpKind {
    SnapshotWrite,
    Flush,
}

#[derive(Debug)]
pub(super) struct CacheState {
    pub(super) resident: TwoQueueResident,
    pub(super) spilled_dirty: HashMap<u64, SpilledDirty>,
    pub(super) resident_temp: HashMap<u64, ResidentTemp>,
    pub(super) active_temp_ops: HashMap<u64, TempOpKind>,
    pub(super) foreground_dirty_eviction_waiters: usize,
    pub(super) force_flush_requested: bool,
    pub(super) stop_requested: bool,
}

impl CacheState {
    pub(super) fn activity_snapshot(&self) -> CacheActivitySnapshot {
        CacheActivitySnapshot {
            dirty_block_count: self.resident.dirty_block_count()
                + self.spilled_dirty.len()
                + self.resident_temp.len(),
            active_temp_op_count: self.active_temp_ops.len(),
        }
    }

    pub(super) fn temp_live_count(&self) -> usize {
        self.spilled_dirty.len() + self.resident_temp.len()
    }

    pub(super) fn temp_in_flight_count(&self) -> usize {
        self.active_temp_ops.len()
    }

    pub(super) fn has_temp_op(&self, block_index: u64) -> bool {
        self.active_temp_ops.contains_key(&block_index)
    }

    pub(super) fn has_resident_temp(&self, block_index: u64) -> bool {
        self.resident_temp.contains_key(&block_index)
    }

    pub(super) fn is_quiescent(&self) -> bool {
        if self.stop_requested
            || !self.spilled_dirty.is_empty()
            || !self.resident_temp.is_empty()
            || !self.active_temp_ops.is_empty()
            || self.foreground_dirty_eviction_waiters != 0
        {
            return false;
        }

        self.resident.is_quiescent()
    }
}
