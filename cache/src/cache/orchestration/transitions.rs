use std::ops::Range;

use super::super::state::CacheRuntimeState;
use crate::CacheError;
use crate::pre_write::PreWriteReservation;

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

/// pre-write 的 dirty ranges 已经并入 flush pending 后释放条目。
pub(super) fn finish_pre_write_flush_submit(
    state: &mut CacheRuntimeState,
    reservation: &PreWriteReservation,
) -> Result<(), CacheError> {
    state
        .pre_write
        .finish_flush_submit(reservation.block_index, reservation.reservation_id)
}
