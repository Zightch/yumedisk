use super::super::Cache;
use super::super::state::{
    CacheRuntimeState, ResidentTemp, SpilledDirty, TempLifecycle, TempOpKind, TempWriteReservation,
};
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{HookPoint, TempConcurrencyRecorder};
use crate::{AtIo, CacheError};

pub(super) fn finish_remote_load_success(
    state: &mut CacheRuntimeState,
    block_index: u64,
    loaded_block: Vec<u8>,
) -> Result<(), CacheError> {
    state.resident.finish_remote_load(block_index, loaded_block)
}

pub(super) fn finish_remote_load_failure(
    state: &mut CacheRuntimeState,
    block_index: u64,
) -> Result<(), CacheError> {
    state.resident.abort_remote_load(block_index)
}

pub(super) fn install_temp_block_to_resident(
    state: &mut CacheRuntimeState,
    block_index: u64,
    loaded_block: Vec<u8>,
    valid_len: usize,
) -> Result<(), CacheError> {
    let inserted = state
        .resident
        .insert_ready(block_index, loaded_block, valid_len)?;
    if inserted.evicted.is_some() {
        return Err(CacheError::InvariantViolation(
            "temp install unexpectedly evicted resident block after reservation",
        ));
    }
    state.move_spilled_dirty_to_resident_temp(block_index)
}

pub(super) fn spill_resident_temp_victim(
    state: &mut CacheRuntimeState,
    block_index: u64,
) -> Result<(), CacheError> {
    let evicted =
        state
            .resident
            .evict_block(block_index)?
            .ok_or(CacheError::InvariantViolation(
                "resident temp-backed victim missing during spill eviction",
            ))?;
    let removed_temp = state.temp_catalog.resident_temp.remove(&block_index);
    debug_assert_eq!(
        removed_temp,
        Some(ResidentTemp {
            lifecycle: TempLifecycle::Alive
        })
    );
    let replaced = state.temp_catalog.spilled_dirty.insert(
        block_index,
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

    Ok(())
}

#[cfg(any(test, feature = "test-hooks"))]
fn record_temp_completion(
    state: &CacheRuntimeState,
    temp_concurrency: &TempConcurrencyRecorder,
    kind: TempOpKind,
) {
    temp_concurrency.record_completion(kind);
    temp_concurrency.record_in_flight(state.temp_in_flight_count());
    temp_concurrency.record_live(state.temp_live_count());
}

pub(super) fn finish_worker_snapshot_temp_write(
    state: &mut CacheRuntimeState,
    reservation: &TempWriteReservation,
    write_succeeded: bool,
    #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
) -> Result<(), CacheError> {
    let removed = state
        .temp_catalog
        .active_temp_ops
        .remove(&reservation.block_index);
    debug_assert_eq!(removed, Some(TempOpKind::SnapshotWrite));
    if write_succeeded {
        state.resident.clear_dirty_ranges(reservation.block_index)?;
        state.temp_catalog.resident_temp.insert(
            reservation.block_index,
            super::super::state::ResidentTemp {
                lifecycle: TempLifecycle::Alive,
            },
        );
    }

    #[cfg(any(test, feature = "test-hooks"))]
    record_temp_completion(state, temp_concurrency, TempOpKind::SnapshotWrite);

    Ok(())
}

pub(super) fn finish_temp_flush_read_failure(
    state: &mut CacheRuntimeState,
    block_index: u64,
    #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
) -> Result<(), CacheError> {
    let removed = state.temp_catalog.active_temp_ops.remove(&block_index);
    debug_assert_eq!(removed, Some(TempOpKind::Flush));
    let removed_spilled = state
        .temp_catalog
        .spilled_dirty
        .remove(&block_index)
        .is_some();
    let removed_resident = state
        .temp_catalog
        .resident_temp
        .remove(&block_index)
        .is_some();
    if !removed_spilled && !removed_resident {
        return Err(CacheError::InvariantViolation(
            "temp read failed for block missing from resident_temp and spilled tables",
        ));
    }

    #[cfg(any(test, feature = "test-hooks"))]
    record_temp_completion(state, temp_concurrency, TempOpKind::Flush);

    Ok(())
}

pub(super) fn finish_temp_flush_write(
    state: &mut CacheRuntimeState,
    block_index: u64,
    write_succeeded: bool,
    #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
) -> Result<(), CacheError> {
    let removed = state.temp_catalog.active_temp_ops.remove(&block_index);
    debug_assert_eq!(removed, Some(TempOpKind::Flush));
    if write_succeeded {
        state.retire_temp_after_flush_success(block_index)?;
    }

    #[cfg(any(test, feature = "test-hooks"))]
    record_temp_completion(state, temp_concurrency, TempOpKind::Flush);

    Ok(())
}

pub(super) fn finish_temp_delete(
    state: &mut CacheRuntimeState,
    block_index: u64,
    delete_succeeded: bool,
    #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
) -> Result<(), CacheError> {
    let removed = state.temp_catalog.active_temp_ops.remove(&block_index);
    debug_assert_eq!(removed, Some(TempOpKind::Delete));
    if delete_succeeded {
        state.remove_retired_temp(block_index)?;
    }

    #[cfg(any(test, feature = "test-hooks"))]
    record_temp_completion(state, temp_concurrency, TempOpKind::Delete);

    Ok(())
}

impl<R: AtIo + 'static> Cache<R> {
    pub(super) fn write_dirty_victim_snapshot(
        &self,
        reservation: &TempWriteReservation,
    ) -> Result<(), CacheError> {
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps
            .hooks()
            .reach_gate(HookPoint::BeforeDirtyVictimSpillTempWrite);
        let result = self
            .deps
            .temp()
            .write_block(reservation.block_index, &reservation.data);
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps
            .hooks()
            .reach_gate(HookPoint::AfterDirtyVictimSpillTempWrite);
        result
    }

    pub(super) fn finish_dirty_victim_snapshot(
        &self,
        state: &mut CacheRuntimeState,
        reservation: &TempWriteReservation,
        write_succeeded: bool,
    ) -> Result<(), CacheError> {
        let removed = state
            .temp_catalog
            .active_temp_ops
            .remove(&reservation.block_index);
        debug_assert_eq!(removed, Some(TempOpKind::SnapshotWrite));
        if !write_succeeded {
            #[cfg(any(test, feature = "test-hooks"))]
            {
                self.deps
                    .temp_concurrency()
                    .record_completion(TempOpKind::SnapshotWrite);
                self.deps
                    .temp_concurrency()
                    .record_in_flight(state.temp_in_flight_count());
                self.deps
                    .temp_concurrency()
                    .record_live(state.temp_live_count());
            }
            return Ok(());
        }

        let evicted = state.resident.evict_block(reservation.block_index)?.ok_or(
            CacheError::InvariantViolation("resident dirty victim missing during spill finalize"),
        )?;
        let _ = state
            .temp_catalog
            .resident_temp
            .remove(&reservation.block_index);
        if !state.can_reuse_retired_spilled_dirty(reservation.block_index) {
            return Err(CacheError::InvariantViolation(
                "spilled dirty block already exists during spill finalize",
            ));
        }
        let replaced = state.temp_catalog.spilled_dirty.insert(
            reservation.block_index,
            SpilledDirty {
                valid_len: evicted.entry.state.valid_len,
                lifecycle: TempLifecycle::Alive,
                reader_count: 0,
            },
        );
        if replaced.is_some_and(|previous| previous.lifecycle == TempLifecycle::Alive) {
            return Err(CacheError::InvariantViolation(
                "spilled dirty block already exists during spill finalize",
            ));
        }

        #[cfg(any(test, feature = "test-hooks"))]
        {
            self.deps
                .temp_concurrency()
                .record_completion(TempOpKind::SnapshotWrite);
            self.deps
                .temp_concurrency()
                .record_in_flight(state.temp_in_flight_count());
            self.deps
                .temp_concurrency()
                .record_live(state.temp_live_count());
        }

        Ok(())
    }
}
