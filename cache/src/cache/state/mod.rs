mod actions;
mod temp_catalog;
mod waiters;

use std::collections::HashMap;

use crate::pre_write::PreWriteCatalog;

pub(super) use actions::{
    BlockLocalWaitReason, PrepareInsertResult, QueuedPreWriteDrain, QueuedTempWrite,
    ReadBlockAction, ResidentAdmissionWaitReason, SnapshotTempWriteMode, TempBudgetWaitReason,
    TempWriteReservation, WaitReason, WorkerAction, WriteBlockAction,
};
pub(super) use temp_catalog::TempCatalog;
#[cfg(test)]
pub(super) use temp_catalog::{ActiveTempOp, ResidentTemp, SpilledDirty};
pub(crate) use temp_catalog::{TempLifecycle, TempOpKind};
pub(super) use waiters::Waiters;

use crate::resident::TwoQueueResident;
use crate::{CacheActivitySnapshot, CacheError};

#[derive(Debug)]
pub(super) struct CacheRuntimeState {
    pub(super) resident: TwoQueueResident,
    pub(super) pre_write: PreWriteCatalog,
    pub(super) temp_catalog: TempCatalog,
    pub(super) waiters: Waiters,
    pub(super) pending_foreground_snapshot_writes: HashMap<u64, QueuedTempWrite>,
    pub(super) pending_foreground_pre_write_drains: HashMap<u64, QueuedPreWriteDrain>,
    pub(super) foreground_job_errors: HashMap<u64, CacheError>,
    pub(super) force_flush_requested: bool,
    pub(super) stop_requested: bool,
}

impl CacheRuntimeState {
    pub(super) fn new(resident: TwoQueueResident, pre_write: PreWriteCatalog) -> Self {
        Self {
            resident,
            pre_write,
            temp_catalog: TempCatalog::new(),
            waiters: Waiters::default(),
            pending_foreground_snapshot_writes: HashMap::new(),
            pending_foreground_pre_write_drains: HashMap::new(),
            foreground_job_errors: HashMap::new(),
            force_flush_requested: false,
            stop_requested: false,
        }
    }

    pub(super) fn activity_snapshot(&self) -> CacheActivitySnapshot {
        CacheActivitySnapshot {
            dirty_block_count: self.resident.dirty_block_count()
                + self.temp_live_count()
                + self.pre_write.len(),
            active_temp_op_count: self.temp_catalog.active_op_count(),
            pre_write_count: self.pre_write.len(),
        }
    }

    pub(super) fn temp_live_count(&self) -> usize {
        self.temp_catalog.live_count()
    }

    pub(super) fn temp_in_flight_count(&self) -> usize {
        self.temp_catalog.in_flight_count()
    }

    pub(super) fn temp_flush_in_flight_count(&self) -> usize {
        self.temp_catalog.flush_in_flight_count()
    }

    pub(super) fn temp_snapshot_write_in_flight_count(&self) -> usize {
        self.temp_catalog.snapshot_write_in_flight_count()
    }

    pub(super) fn has_active_temp_op(&self, block_index: u64) -> bool {
        self.temp_catalog.has_active_op(block_index)
    }

    pub(super) fn has_snapshot_temp_write(&self, block_index: u64) -> bool {
        self.temp_catalog.has_snapshot_write(block_index)
    }

    pub(super) fn resident_admission_blocked_by_temp_op(&self, block_index: u64) -> bool {
        self.has_active_temp_op(block_index)
    }

    pub(super) fn resident_promotion_blocked_by_temp_state(&self, block_index: u64) -> bool {
        self.has_resident_temp(block_index) || self.has_active_temp_op(block_index)
    }

    pub(super) fn reserve_snapshot_temp_write(
        &mut self,
        block_index: u64,
        claims_new_live_slot: bool,
    ) {
        self.temp_catalog
            .reserve_snapshot_write(block_index, claims_new_live_slot);
    }

    pub(super) fn reserve_temp_flush(&mut self, block_index: u64) {
        self.temp_catalog.reserve_flush(block_index);
    }

    pub(super) fn reserve_temp_delete(&mut self, block_index: u64) {
        self.temp_catalog.reserve_delete(block_index);
    }

    pub(super) fn finish_temp_op(&mut self, block_index: u64, expected: TempOpKind) {
        self.temp_catalog.finish_op(block_index, expected);
    }

    pub(super) fn select_alive_temp_for_flush(&self) -> Option<u64> {
        self.temp_catalog.select_alive_temp_for_flush()
    }

    pub(super) fn select_retired_temp_for_delete(&self) -> Option<u64> {
        self.temp_catalog.select_retired_temp_for_delete()
    }

    pub(super) fn install_resident_temp(&mut self, block_index: u64) {
        self.temp_catalog.install_resident_temp(block_index);
    }

    pub(super) fn spill_resident_temp(
        &mut self,
        block_index: u64,
        valid_len: usize,
    ) -> Result<(), CacheError> {
        self.temp_catalog
            .spill_resident_temp(block_index, valid_len)
    }

    pub(super) fn remove_temp_after_read_failure(
        &mut self,
        block_index: u64,
    ) -> Result<(), CacheError> {
        self.temp_catalog
            .remove_temp_after_read_failure(block_index)
    }

    pub(super) fn finish_dirty_victim_snapshot(
        &mut self,
        block_index: u64,
        valid_len: usize,
    ) -> Result<(), CacheError> {
        self.temp_catalog
            .finish_dirty_victim_snapshot(block_index, valid_len)
    }

    pub(super) fn install_pre_write_temp(
        &mut self,
        block_index: u64,
        valid_len: usize,
    ) -> Result<(), CacheError> {
        self.temp_catalog
            .install_pre_write_temp(block_index, valid_len)
    }

    pub(super) fn has_resident_temp(&self, block_index: u64) -> bool {
        self.temp_catalog.has_resident_temp(block_index)
    }

    pub(super) fn is_temp_installing(&self, block_index: u64) -> bool {
        self.temp_catalog.is_installing_to_resident(block_index)
    }

    pub(super) fn try_begin_spilled_dirty_reader(&mut self, block_index: u64) -> Option<usize> {
        self.temp_catalog
            .try_begin_spilled_dirty_reader(block_index)
    }

    pub(super) fn try_begin_spilled_dirty_install(&mut self, block_index: u64) -> Option<usize> {
        self.temp_catalog
            .try_begin_spilled_dirty_install(block_index)
    }

    pub(super) fn finish_spilled_dirty_reader(
        &mut self,
        block_index: u64,
    ) -> Result<(), CacheError> {
        self.temp_catalog.finish_spilled_dirty_reader(block_index)
    }

    pub(super) fn finish_temp_install(&mut self, block_index: u64) {
        self.temp_catalog.finish_temp_install(block_index);
    }

    pub(super) fn move_spilled_dirty_to_resident_temp(
        &mut self,
        block_index: u64,
    ) -> Result<(), CacheError> {
        self.temp_catalog
            .move_spilled_dirty_to_resident_temp(block_index)
    }

    pub(super) fn retire_temp_after_flush_success(
        &mut self,
        block_index: u64,
    ) -> Result<(), CacheError> {
        self.temp_catalog.retire_after_flush_success(block_index)
    }

    pub(super) fn remove_retired_temp(&mut self, block_index: u64) -> Result<(), CacheError> {
        self.temp_catalog.remove_retired_temp(block_index)
    }

    pub(super) fn begin_foreground_dirty_eviction_waiter(&mut self) {
        self.waiters.begin_foreground_dirty_eviction_waiter();
    }

    pub(super) fn release_foreground_dirty_eviction_waiter(&mut self) -> Result<(), CacheError> {
        self.waiters.release_foreground_dirty_eviction_waiter()
    }

    pub(super) fn has_foreground_dirty_eviction_waiters(&self) -> bool {
        self.waiters.has_foreground_dirty_eviction_waiters()
    }

    pub(super) fn can_reserve_new_temp_slot(&self, slot_limit: usize) -> bool {
        self.temp_live_count() + self.temp_catalog.slot_claim_in_flight_count() < slot_limit
    }

    pub(super) fn enqueue_foreground_snapshot_write(&mut self, job: QueuedTempWrite) {
        let replaced = self
            .pending_foreground_snapshot_writes
            .insert(job.reservation.block_index, job);
        debug_assert!(replaced.is_none());
    }

    pub(super) fn take_next_foreground_snapshot_write(&mut self) -> Option<QueuedTempWrite> {
        let block_index = self
            .pending_foreground_snapshot_writes
            .keys()
            .copied()
            .min()?;
        self.pending_foreground_snapshot_writes.remove(&block_index)
    }

    pub(super) fn enqueue_foreground_pre_write_drain(&mut self, job: QueuedPreWriteDrain) {
        let replaced = self
            .pending_foreground_pre_write_drains
            .insert(job.reservation.block_index, job);
        debug_assert!(replaced.is_none());
    }

    pub(super) fn take_next_foreground_pre_write_drain(&mut self) -> Option<QueuedPreWriteDrain> {
        let block_index = self.pending_foreground_pre_write_drains.keys().copied().min()?;
        self.pending_foreground_pre_write_drains.remove(&block_index)
    }

    pub(super) fn record_foreground_job_error(&mut self, block_index: u64, error: CacheError) {
        self.foreground_job_errors.insert(block_index, error);
    }

    pub(super) fn take_foreground_job_error(&mut self, block_index: u64) -> Option<CacheError> {
        self.foreground_job_errors.remove(&block_index)
    }

    pub(super) fn is_quiescent(&self) -> bool {
        if self.stop_requested
            || !self.pre_write.is_quiescent()
            || !self.temp_catalog.is_quiescent()
            || !self.waiters.is_quiescent()
            || !self.pending_foreground_snapshot_writes.is_empty()
            || !self.pending_foreground_pre_write_drains.is_empty()
        {
            return false;
        }

        self.resident.is_quiescent()
    }
}
