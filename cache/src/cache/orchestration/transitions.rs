use std::ops::Range;

use super::super::Cache;
use super::super::state::{CacheRuntimeState, TempOpKind, TempWriteReservation};
use crate::pre_write::{PreWriteReservation, PreWriteReservationKind};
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

pub(super) fn install_pre_write_block_to_resident(
    state: &mut CacheRuntimeState,
    reservation: &PreWriteReservation,
    valid_len: usize,
    loaded_block: Vec<u8>,
    dirty_ranges: &[Range<usize>],
) -> Result<(), CacheError> {
    let inserted = state
        .resident
        .insert_ready(reservation.block_index, loaded_block, valid_len)?;
    if inserted.evicted.is_some() {
        return Err(CacheError::InvariantViolation(
            "pre_write install unexpectedly evicted resident block after reservation",
        ));
    }
    state
        .resident
        .mark_dirty_ranges(reservation.block_index, dirty_ranges)?;
    match reservation.kind {
        PreWriteReservationKind::ReadMaterialize => {
            state
                .pre_write
                .finish_read_materialize(reservation.block_index, reservation.reservation_id)
        }
        PreWriteReservationKind::TempDrain { .. } => Err(CacheError::InvariantViolation(
            "pre_write temp drain reservation used for resident install",
        )),
    }
}

pub(super) fn cancel_pre_write_reservation(
    state: &mut CacheRuntimeState,
    reservation: &PreWriteReservation,
) -> Result<(), CacheError> {
    state
        .pre_write
        .cancel_reservation(reservation.block_index, reservation.reservation_id)
}

pub(super) fn finish_pre_write_temp_write(
    state: &mut CacheRuntimeState,
    reservation: &PreWriteReservation,
    valid_len: usize,
    write_succeeded: bool,
    #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
) -> Result<(), CacheError> {
    state.finish_temp_op(reservation.block_index, TempOpKind::SnapshotWrite);
    if write_succeeded {
        state.install_pre_write_temp(reservation.block_index, valid_len)?;
        match reservation.kind {
            PreWriteReservationKind::TempDrain { .. } => {
                state
                    .pre_write
                    .finish_temp_drain(reservation.block_index, reservation.reservation_id)?;
            }
            PreWriteReservationKind::ReadMaterialize => {
                return Err(CacheError::InvariantViolation(
                    "pre_write read reservation used for temp drain finalize",
                ));
            }
        }
    } else {
        state
            .pre_write
            .cancel_reservation(reservation.block_index, reservation.reservation_id)?;
    }

    #[cfg(any(test, feature = "test-hooks"))]
    record_temp_completion(state, temp_concurrency, TempOpKind::SnapshotWrite);

    Ok(())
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
    state.spill_resident_temp(block_index, evicted.entry.state.valid_len)?;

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
    state.finish_temp_op(reservation.block_index, TempOpKind::SnapshotWrite);
    if write_succeeded {
        state.resident.clear_dirty_ranges(reservation.block_index)?;
        state.install_resident_temp(reservation.block_index);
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
    state.finish_temp_op(block_index, TempOpKind::Flush);
    state.remove_temp_after_read_failure(block_index)?;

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
    state.finish_temp_op(block_index, TempOpKind::Flush);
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
    state.finish_temp_op(block_index, TempOpKind::Delete);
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
        state.finish_temp_op(reservation.block_index, TempOpKind::SnapshotWrite);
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
        state
            .finish_dirty_victim_snapshot(reservation.block_index, evicted.entry.state.valid_len)?;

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
