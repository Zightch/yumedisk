use std::collections::{HashMap, HashSet};

use crate::CacheError;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TempLifecycle {
    Alive,
    DeadPendingDelete,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct SpilledDirty {
    pub(crate) valid_len: usize,
    pub(crate) lifecycle: TempLifecycle,
    pub(crate) reader_count: usize,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct ResidentTemp {
    pub(crate) lifecycle: TempLifecycle,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum TempOpKind {
    SnapshotWrite,
    Flush,
    Delete,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct ActiveTempOp {
    pub(crate) kind: TempOpKind,
    pub(crate) claims_new_live_slot: bool,
}

#[derive(Debug)]
pub(crate) struct TempCatalog {
    pub(crate) spilled_dirty: HashMap<u64, SpilledDirty>,
    pub(crate) resident_temp: HashMap<u64, ResidentTemp>,
    pub(crate) active_temp_ops: HashMap<u64, ActiveTempOp>,
    pub(crate) temp_installing_to_resident: HashSet<u64>,
}

impl TempOpKind {
    #[cfg(any(test, feature = "test-hooks"))]
    pub(super) fn counts_against_io_parallelism(self) -> bool {
        matches!(self, Self::SnapshotWrite | Self::Flush)
    }
}

impl TempCatalog {
    pub(super) fn new() -> Self {
        Self {
            spilled_dirty: HashMap::new(),
            resident_temp: HashMap::new(),
            active_temp_ops: HashMap::new(),
            temp_installing_to_resident: HashSet::new(),
        }
    }

    pub(super) fn live_count(&self) -> usize {
        self.alive_temp_block_indices().count()
    }

    /// 返回每个处于 `Alive` 的 block_index 恰好一次。
    ///
    /// 唯一性依赖“迁移先删后插”的前提：`move_spilled_dirty_to_resident_temp`
    /// 先移除 `spilled_dirty` 条目再插入 `resident_temp`，因此同一 block 不会同时
    /// 出现在两张表中。下面的过滤和 debug 断言都守住这个前提。
    pub(super) fn alive_temp_block_indices(&self) -> impl Iterator<Item = u64> + '_ {
        debug_assert!(
            self.spilled_dirty
                .keys()
                .all(|block_index| !self.resident_temp.contains_key(block_index)),
            "temp catalog holds the same block in spilled_dirty and resident_temp"
        );
        let spilled_alive = self
            .spilled_dirty
            .iter()
            .filter(|(_, spilled)| spilled.lifecycle == TempLifecycle::Alive)
            .map(|(&block_index, _)| block_index);
        let resident_alive = self
            .resident_temp
            .iter()
            .filter(|(block_index, temp)| {
                temp.lifecycle == TempLifecycle::Alive
                    && !self.spilled_dirty.contains_key(block_index)
            })
            .map(|(&block_index, _)| block_index);
        spilled_alive.chain(resident_alive)
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub(super) fn in_flight_count(&self) -> usize {
        self.active_temp_ops
            .values()
            .filter(|op| op.kind.counts_against_io_parallelism())
            .count()
    }

    pub(super) fn flush_in_flight_count(&self) -> usize {
        self.active_temp_ops
            .values()
            .filter(|op| matches!(op.kind, TempOpKind::Flush))
            .count()
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub(super) fn snapshot_write_in_flight_count(&self) -> usize {
        self.active_temp_ops
            .values()
            .filter(|op| matches!(op.kind, TempOpKind::SnapshotWrite))
            .count()
    }

    pub(super) fn slot_claim_in_flight_count(&self) -> usize {
        self.active_temp_ops
            .values()
            .filter(|op| op.claims_new_live_slot)
            .count()
    }

    pub(super) fn has_active_op(&self, block_index: u64) -> bool {
        self.active_temp_ops.contains_key(&block_index)
    }

    pub(super) fn has_snapshot_write(&self, block_index: u64) -> bool {
        self.active_temp_ops
            .get(&block_index)
            .is_some_and(|op| matches!(op.kind, TempOpKind::SnapshotWrite))
    }

    pub(super) fn active_op_count(&self) -> usize {
        self.active_temp_ops.len()
    }

    pub(super) fn reserve_snapshot_write(&mut self, block_index: u64, claims_new_live_slot: bool) {
        let replaced = self.active_temp_ops.insert(
            block_index,
            ActiveTempOp {
                kind: TempOpKind::SnapshotWrite,
                claims_new_live_slot,
            },
        );
        debug_assert!(
            replaced.is_none(),
            "duplicate snapshot reservation for block {} previous={:?}",
            block_index,
            replaced
        );
    }

    pub(super) fn reserve_flush(&mut self, block_index: u64) {
        let replaced = self.active_temp_ops.insert(
            block_index,
            ActiveTempOp {
                kind: TempOpKind::Flush,
                claims_new_live_slot: false,
            },
        );
        debug_assert!(replaced.is_none());
    }

    pub(super) fn reserve_delete(&mut self, block_index: u64) {
        let replaced = self.active_temp_ops.insert(
            block_index,
            ActiveTempOp {
                kind: TempOpKind::Delete,
                claims_new_live_slot: false,
            },
        );
        debug_assert!(replaced.is_none());
    }

    pub(super) fn finish_op(&mut self, block_index: u64, expected: TempOpKind) {
        let removed = self.active_temp_ops.remove(&block_index);
        debug_assert_eq!(removed.map(|op| op.kind), Some(expected));
    }

    pub(super) fn select_alive_temp_for_flush(&self) -> Option<u64> {
        let spilled_block_index = self
            .spilled_dirty
            .iter()
            .filter(|(block_index, spilled)| {
                spilled.lifecycle == TempLifecycle::Alive && !self.has_active_op(**block_index)
            })
            .map(|(block_index, _)| *block_index)
            .min();
        if spilled_block_index.is_some() {
            return spilled_block_index;
        }

        self.resident_temp
            .iter()
            .filter(|(block_index, temp)| {
                temp.lifecycle == TempLifecycle::Alive && !self.has_active_op(**block_index)
            })
            .map(|(block_index, _)| *block_index)
            .min()
    }

    pub(super) fn select_retired_temp_for_delete(&self) -> Option<u64> {
        self.spilled_dirty
            .keys()
            .chain(self.resident_temp.keys())
            .copied()
            .filter(|block_index| self.can_delete_temp(*block_index))
            .min()
    }

    pub(super) fn install_resident_temp(&mut self, block_index: u64) {
        self.resident_temp.insert(
            block_index,
            ResidentTemp {
                lifecycle: TempLifecycle::Alive,
            },
        );
    }

    pub(super) fn spill_resident_temp(
        &mut self,
        block_index: u64,
        valid_len: usize,
    ) -> Result<(), CacheError> {
        let removed_temp = self.resident_temp.remove(&block_index);
        debug_assert_eq!(
            removed_temp,
            Some(ResidentTemp {
                lifecycle: TempLifecycle::Alive
            })
        );
        let replaced = self.spilled_dirty.insert(
            block_index,
            SpilledDirty {
                valid_len,
                lifecycle: TempLifecycle::Alive,
                reader_count: 0,
            },
        );
        if replaced.is_some() {
            return Err(CacheError::InvariantViolation(
                "spilled dirty block already exists during spill eviction",
            ));
        }

        Ok(())
    }

    pub(super) fn remove_temp_after_read_failure(
        &mut self,
        block_index: u64,
    ) -> Result<(), CacheError> {
        let removed_spilled = self.spilled_dirty.remove(&block_index).is_some();
        let removed_resident = self.resident_temp.remove(&block_index).is_some();
        if !removed_spilled && !removed_resident {
            return Err(CacheError::InvariantViolation(
                "temp read failed for block missing from resident_temp and spilled tables",
            ));
        }

        Ok(())
    }

    pub(super) fn finish_dirty_victim_snapshot(
        &mut self,
        block_index: u64,
        valid_len: usize,
    ) -> Result<(), CacheError> {
        let _ = self.resident_temp.remove(&block_index);
        if !self.can_reuse_retired_spilled_dirty(block_index) {
            return Err(CacheError::InvariantViolation(
                "spilled dirty block already exists during spill finalize",
            ));
        }
        let replaced = self.spilled_dirty.insert(
            block_index,
            SpilledDirty {
                valid_len,
                lifecycle: TempLifecycle::Alive,
                reader_count: 0,
            },
        );
        if replaced.is_some_and(|previous| previous.lifecycle == TempLifecycle::Alive) {
            return Err(CacheError::InvariantViolation(
                "spilled dirty block already exists during spill finalize",
            ));
        }

        Ok(())
    }

    pub(super) fn install_pre_write_temp(
        &mut self,
        block_index: u64,
        valid_len: usize,
    ) -> Result<(), CacheError> {
        if !self.can_reuse_retired_spilled_dirty(block_index) {
            return Err(CacheError::InvariantViolation(
                "spilled dirty block already exists during pre_write temp install",
            ));
        }
        let replaced = self.spilled_dirty.insert(
            block_index,
            SpilledDirty {
                valid_len,
                lifecycle: TempLifecycle::Alive,
                reader_count: 0,
            },
        );
        if replaced.is_some_and(|previous| previous.lifecycle == TempLifecycle::Alive) {
            return Err(CacheError::InvariantViolation(
                "spilled dirty block already exists during pre_write temp install",
            ));
        }
        Ok(())
    }

    pub(super) fn has_resident_temp(&self, block_index: u64) -> bool {
        self.resident_temp
            .get(&block_index)
            .is_some_and(|temp| temp.lifecycle == TempLifecycle::Alive)
    }

    pub(super) fn is_installing_to_resident(&self, block_index: u64) -> bool {
        self.temp_installing_to_resident.contains(&block_index)
    }

    pub(super) fn has_alive_spilled_dirty(&self, block_index: u64) -> bool {
        self.spilled_dirty
            .get(&block_index)
            .is_some_and(|spilled| spilled.lifecycle == TempLifecycle::Alive)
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
        if self.has_active_op(block_index) {
            return false;
        }
        match self.spilled_dirty.get(&block_index) {
            Some(spilled) => {
                spilled.lifecycle == TempLifecycle::DeadPendingDelete && spilled.reader_count == 0
            }
            None => true,
        }
    }

    pub(super) fn can_delete_temp(&self, block_index: u64) -> bool {
        if self.has_active_op(block_index) {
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

    pub(super) fn retire_after_flush_success(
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
        self.spilled_dirty.is_empty()
            && self.resident_temp.is_empty()
            && self.active_temp_ops.is_empty()
            && self.temp_installing_to_resident.is_empty()
    }
}
