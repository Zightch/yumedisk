use std::collections::{HashMap, HashSet};

use crate::{CacheActivitySnapshot, CacheError};
use crate::resident::TwoQueueResident;

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) enum ReadBlockAction {
    Copied,
    LoadRemote { block_index: u64, block_base: u64 },
    LoadTemp { block_index: u64 },
    WriteDirtyVictimSnapshot(TempWriteReservation),
    Wait(WaitReason),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) enum WriteBlockAction {
    Patched,
    LoadRemote { block_index: u64, block_base: u64 },
    LoadTempForInstall { block_index: u64 },
    WriteDirtyVictimSnapshot(TempWriteReservation),
    Wait(WaitReason),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum WaitReason {
    Generic,
    DirtyEvictionTempSlot,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TempLifecycle {
    Alive,
    DeadPendingDelete,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) struct SpilledDirty {
    pub(super) valid_len: usize,
    pub(super) lifecycle: TempLifecycle,
    pub(super) reader_count: usize,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) struct ResidentTemp {
    pub(super) lifecycle: TempLifecycle,
}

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
    DeleteTemp { block_index: u64 },
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum TempOpKind {
    SnapshotWrite,
    Flush,
    Delete,
}

#[derive(Debug)]
pub(super) struct CacheState {
    pub(super) resident: TwoQueueResident,
    pub(super) spilled_dirty: HashMap<u64, SpilledDirty>,
    pub(super) resident_temp: HashMap<u64, ResidentTemp>,
    pub(super) active_temp_ops: HashMap<u64, TempOpKind>,
    pub(super) temp_installing_to_resident: HashSet<u64>,
    pub(super) foreground_dirty_eviction_waiters: usize,
    pub(super) force_flush_requested: bool,
    pub(super) stop_requested: bool,
}

impl TempOpKind {
    pub(super) fn counts_against_slots(self) -> bool {
        matches!(self, Self::SnapshotWrite | Self::Flush)
    }
}

impl CacheState {
    pub(super) fn activity_snapshot(&self) -> CacheActivitySnapshot {
        CacheActivitySnapshot {
            dirty_block_count: self.resident.dirty_block_count() + self.temp_live_count(),
            active_temp_op_count: self.active_temp_ops.len(),
        }
    }

    pub(super) fn temp_live_count(&self) -> usize {
        self.spilled_dirty
            .values()
            .filter(|spilled| spilled.lifecycle == TempLifecycle::Alive)
            .count()
            + self
                .resident_temp
                .values()
                .filter(|temp| temp.lifecycle == TempLifecycle::Alive)
                .count()
    }

    pub(super) fn temp_in_flight_count(&self) -> usize {
        self.active_temp_ops
            .values()
            .filter(|kind| kind.counts_against_slots())
            .count()
    }

    pub(super) fn has_any_temp_op(&self, block_index: u64) -> bool {
        self.active_temp_ops.contains_key(&block_index)
    }

    pub(super) fn has_snapshot_temp_write(&self, block_index: u64) -> bool {
        self.active_temp_ops
            .get(&block_index)
            .is_some_and(|kind| matches!(kind, TempOpKind::SnapshotWrite))
    }

    pub(super) fn has_resident_temp(&self, block_index: u64) -> bool {
        self.resident_temp
            .get(&block_index)
            .is_some_and(|temp| temp.lifecycle == TempLifecycle::Alive)
    }

    pub(super) fn is_temp_installing(&self, block_index: u64) -> bool {
        self.temp_installing_to_resident.contains(&block_index)
    }

    pub(super) fn try_begin_spilled_dirty_reader(&mut self, block_index: u64) -> Option<usize> {
        let spilled = self.spilled_dirty.get_mut(&block_index)?;
        if spilled.lifecycle != TempLifecycle::Alive {
            return None;
        }

        spilled.reader_count += 1;
        Some(spilled.valid_len)
    }

    pub(super) fn try_begin_spilled_dirty_install(&mut self, block_index: u64) -> Option<usize> {
        if self.temp_installing_to_resident.contains(&block_index) {
            return None;
        }

        let valid_len = {
            let spilled = self.spilled_dirty.get_mut(&block_index)?;
            if spilled.lifecycle != TempLifecycle::Alive {
                return None;
            }
            spilled.reader_count += 1;
            spilled.valid_len
        };
        let inserted = self.temp_installing_to_resident.insert(block_index);
        debug_assert!(inserted);
        Some(valid_len)
    }

    pub(super) fn finish_spilled_dirty_reader(
        &mut self,
        block_index: u64,
    ) -> Result<(), CacheError> {
        let Some(spilled) = self.spilled_dirty.get_mut(&block_index) else {
            return Ok(());
        };
        if spilled.reader_count == 0 {
            return Err(CacheError::InvariantViolation(
                "spilled dirty reader count underflow",
            ));
        }

        spilled.reader_count -= 1;
        Ok(())
    }

    pub(super) fn finish_temp_install(&mut self, block_index: u64) {
        let _ = self.temp_installing_to_resident.remove(&block_index);
    }

    pub(super) fn move_spilled_dirty_to_resident_temp(
        &mut self,
        block_index: u64,
    ) -> Result<(), CacheError> {
        let Some(spilled) = self.spilled_dirty.remove(&block_index) else {
            return Ok(());
        };
        if spilled.reader_count != 0 {
            return Err(CacheError::InvariantViolation(
                "spilled dirty moved to resident temp while readers are still active",
            ));
        }

        let replaced = self.resident_temp.insert(
            block_index,
            ResidentTemp {
                lifecycle: spilled.lifecycle,
            },
        );
        if replaced.is_some() {
            return Err(CacheError::InvariantViolation(
                "resident temp already exists while promoting spilled dirty back to resident",
            ));
        }
        Ok(())
    }

    pub(super) fn can_reuse_retired_spilled_dirty(&self, block_index: u64) -> bool {
        match self.spilled_dirty.get(&block_index) {
            Some(spilled) => {
                spilled.lifecycle == TempLifecycle::DeadPendingDelete && spilled.reader_count == 0
            }
            None => true,
        }
    }

    pub(super) fn can_delete_temp(&self, block_index: u64) -> bool {
        if self.has_any_temp_op(block_index) {
            return false;
        }

        if let Some(spilled) = self.spilled_dirty.get(&block_index) {
            return spilled.lifecycle == TempLifecycle::DeadPendingDelete
                && spilled.reader_count == 0;
        }

        self.resident_temp
            .get(&block_index)
            .is_some_and(|temp| temp.lifecycle == TempLifecycle::DeadPendingDelete)
    }

    pub(super) fn retire_temp_after_flush_success(
        &mut self,
        block_index: u64,
    ) -> Result<(), CacheError> {
        if let Some(spilled) = self.spilled_dirty.get_mut(&block_index) {
            if spilled.lifecycle != TempLifecycle::Alive {
                return Err(CacheError::InvariantViolation(
                    "spilled dirty temp retired from non-alive state",
                ));
            }
            spilled.lifecycle = TempLifecycle::DeadPendingDelete;
            return Ok(());
        }

        if let Some(temp) = self.resident_temp.get_mut(&block_index) {
            if temp.lifecycle != TempLifecycle::Alive {
                return Err(CacheError::InvariantViolation(
                    "resident temp retired from non-alive state",
                ));
            }
            temp.lifecycle = TempLifecycle::DeadPendingDelete;
            return Ok(());
        }

        Err(CacheError::InvariantViolation(
            "flushed temp block missing from resident_temp and spilled tables",
        ))
    }

    pub(super) fn remove_retired_temp(&mut self, block_index: u64) -> Result<(), CacheError> {
        if let Some(spilled) = self.spilled_dirty.get(&block_index) {
            if spilled.lifecycle != TempLifecycle::DeadPendingDelete || spilled.reader_count != 0 {
                return Err(CacheError::InvariantViolation(
                    "spilled dirty temp removed before retire/delete preconditions",
                ));
            }
            let removed = self.spilled_dirty.remove(&block_index);
            debug_assert!(removed.is_some());
            return Ok(());
        }

        if let Some(temp) = self.resident_temp.get(&block_index) {
            if temp.lifecycle != TempLifecycle::DeadPendingDelete {
                return Err(CacheError::InvariantViolation(
                    "resident temp removed before retire/delete preconditions",
                ));
            }
            let removed = self.resident_temp.remove(&block_index);
            debug_assert!(removed.is_some());
            return Ok(());
        }

        Err(CacheError::InvariantViolation(
            "retired temp block missing during delete finalize",
        ))
    }

    pub(super) fn is_quiescent(&self) -> bool {
        if self.stop_requested
            || !self.spilled_dirty.is_empty()
            || !self.resident_temp.is_empty()
            || !self.active_temp_ops.is_empty()
            || !self.temp_installing_to_resident.is_empty()
            || self.foreground_dirty_eviction_waiters != 0
        {
            return false;
        }

        self.resident.is_quiescent()
    }
}
