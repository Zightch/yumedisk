use std::ops::Range;

use super::super::state::{CacheRuntimeState, QueuedTempWrite, SnapshotTempWriteMode, TempOpKind};
use crate::CacheError;
use crate::pre_write::{PreWriteReservation, PreWriteReservationKind};
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::TempConcurrencyRecorder;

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

pub(super) fn finish_temp_install_success(
    state: &mut CacheRuntimeState,
    block_index: u64,
    loaded_block: Vec<u8>,
) -> Result<(), CacheError> {
    let reader_result = state.finish_spilled_dirty_reader(block_index);
    let load_result = finish_remote_load_success(state, block_index, loaded_block);
    let move_result = if load_result.is_ok() {
        state.move_spilled_dirty_to_resident_temp(block_index)
    } else {
        Ok(())
    };
    state.finish_temp_install(block_index);
    reader_result?;
    load_result?;
    move_result
}

pub(super) fn finish_temp_install_failure(
    state: &mut CacheRuntimeState,
    block_index: u64,
) -> Result<(), CacheError> {
    let reader_result = state.finish_spilled_dirty_reader(block_index);
    let abort_result = finish_remote_load_failure(state, block_index);
    state.finish_temp_install(block_index);
    reader_result?;
    abort_result
}

pub(super) fn finish_pre_write_materialize_success(
    state: &mut CacheRuntimeState,
    reservation: &PreWriteReservation,
    loaded_block: Vec<u8>,
    dirty_ranges: &[Range<usize>],
) -> Result<(), CacheError> {
    finish_remote_load_success(state, reservation.block_index, loaded_block)?;
    state
        .resident
        .mark_dirty_ranges(reservation.block_index, dirty_ranges)?;
    state
        .pre_write
        .finish_read_materialize(reservation.block_index, reservation.reservation_id)
}

pub(super) fn finish_pre_write_materialize_failure(
    state: &mut CacheRuntimeState,
    reservation: &PreWriteReservation,
) -> Result<(), CacheError> {
    let abort_result = finish_remote_load_failure(state, reservation.block_index);
    let cancel_result = state
        .pre_write
        .cancel_reservation(reservation.block_index, reservation.reservation_id);
    abort_result?;
    cancel_result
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

pub(super) fn cancel_pre_write_temp_write(
    state: &mut CacheRuntimeState,
    reservation: &PreWriteReservation,
    #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
) -> Result<(), CacheError> {
    state
        .pre_write
        .cancel_reservation(reservation.block_index, reservation.reservation_id)?;
    state.finish_temp_op(reservation.block_index, TempOpKind::SnapshotWrite);

    #[cfg(any(test, feature = "test-hooks"))]
    record_temp_completion(state, temp_concurrency, TempOpKind::SnapshotWrite);

    Ok(())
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
    temp_concurrency.record_flush_in_flight(state.temp_flush_in_flight_count());
    temp_concurrency.record_snapshot_write_in_flight(state.temp_snapshot_write_in_flight_count());
    temp_concurrency.record_live(state.temp_live_count());
}

pub(super) fn finish_snapshot_temp_write(
    state: &mut CacheRuntimeState,
    queued: &QueuedTempWrite,
    write_succeeded: bool,
    #[cfg(any(test, feature = "test-hooks"))] temp_concurrency: &TempConcurrencyRecorder,
) -> Result<(), CacheError> {
    state.finish_temp_op(queued.reservation.block_index, TempOpKind::SnapshotWrite);
    if write_succeeded {
        match queued.mode {
            SnapshotTempWriteMode::BackgroundResidentSnapshot => {
                state
                    .resident
                    .clear_dirty_ranges(queued.reservation.block_index)?;
                state.install_resident_temp(queued.reservation.block_index);
            }
            SnapshotTempWriteMode::ForegroundDirtyVictimEvict => {
                let evicted = state
                    .resident
                    .evict_block(queued.reservation.block_index)?
                    .ok_or(CacheError::InvariantViolation(
                        "resident dirty victim missing during spill finalize",
                    ))?;
                state.finish_dirty_victim_snapshot(
                    queued.reservation.block_index,
                    evicted.entry.state.valid_len,
                )?;
            }
        }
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
