//! `AK_DISK_OPS` callback table and the thin FFI boundary.

use std::ffi::c_void;

use crate::appkernel::{
    AK_STATUS_INVALID_PARAMETER, AK_STATUS_SUCCESS, AkDiskEvent, AkDiskEventType, AkDiskOps,
    AkEventResult, AkReadOp, AkStatus, AkWriteOp,
};
use crate::disk::{DiskInner, lock_state};

use crate::disk::staging::SlotData;
use crate::types::MAX_SLOT_BUFFERS;

pub(crate) fn disk_ops(page_delivery: bool) -> AkDiskOps {
    if page_delivery {
        AkDiskOps {
            read_bytes: None,
            acquire_write_slot_buffer: None,
            release_write_slot_buffer: None,
            stage_write: None,
            on_event: Some(cb_on_event),
            write_event_finished: None,
            read_source: None,
            release_read_sources: None,
            write_target: None,
            release_write_targets: None,
        }
    } else {
        AkDiskOps {
            read_bytes: Some(cb_read_bytes),
            acquire_write_slot_buffer: Some(cb_acquire_write_slot_buffer),
            release_write_slot_buffer: Some(cb_release_write_slot_buffer),
            stage_write: Some(cb_stage_write),
            on_event: Some(cb_on_event),
            write_event_finished: Some(cb_write_event_finished),
            read_source: Some(cb_read_source),
            release_read_sources: Some(cb_release_read_sources),
            write_target: Some(cb_write_target),
            release_write_targets: Some(cb_release_write_targets),
        }
    }
}

fn inner_from_ctx<'a>(disk_ctx: *mut c_void) -> Option<&'a DiskInner> {
    // SAFETY: AppKernel passes the live disk_ctx registered with AkCreateDisk.
    unsafe { disk_ctx.cast::<DiskInner>().as_ref() }
}

unsafe extern "C" fn cb_read_bytes(
    disk_ctx: *mut c_void,
    op: *const AkReadOp,
    out_buffer: *mut c_void,
    out_data_length: *mut u32,
) -> AkStatus {
    if op.is_null() || out_data_length.is_null() {
        return AK_STATUS_INVALID_PARAMETER;
    }
    // SAFETY: op is non-null and points to an AK_READ_OP valid for this callback.
    let op = unsafe { *op };
    let length = op.DataLength as usize;
    if length > 0 && out_buffer.is_null() {
        return AK_STATUS_INVALID_PARAMETER;
    }
    let Some(inner) = inner_from_ctx(disk_ctx) else {
        return AK_STATUS_INVALID_PARAMETER;
    };
    let out: &mut [u8] = if length == 0 {
        &mut []
    } else {
        // SAFETY: AppKernel provides a writable buffer of DataLength bytes.
        unsafe { std::slice::from_raw_parts_mut(out_buffer.cast::<u8>(), length) }
    };
    match inner.read_bytes(op.OffsetBytes, out) {
        Ok(()) => {
            // SAFETY: out_data_length is non-null and writable per the C contract.
            unsafe {
                *out_data_length = op.DataLength;
            }
            AK_STATUS_SUCCESS
        }
        Err(status) => status,
    }
}

unsafe extern "C" fn cb_acquire_write_slot_buffer(
    disk_ctx: *mut c_void,
    capacity: u32,
) -> *mut c_void {
    let Some(disk) = inner_from_ctx(disk_ctx).filter(|_| capacity != 0) else {
        return std::ptr::null_mut();
    };
    let cached = {
        let mut state = lock_state(disk);
        let pool = &mut state.slot_pool;
        pool.iter()
            .position(|slot| slot.len() == capacity as usize)
            .map(|i| pool.swap_remove(i))
    };
    let slot = cached.unwrap_or_else(|| vec![0; capacity as usize].into_boxed_slice());
    Box::into_raw(slot).cast::<c_void>()
}

/// # Safety
/// AK returns one allocation from cb_acquire_write_slot_buffer, exactly once,
/// either on explicit release or when staging accepts ownership.
unsafe fn take_slot(buffer: *mut c_void, capacity: u32) -> Box<[u8]> {
    let slice = std::ptr::slice_from_raw_parts_mut(buffer.cast::<u8>(), capacity as usize);
    unsafe { Box::from_raw(slice) }
}

unsafe extern "C" fn cb_release_write_slot_buffer(
    disk_ctx: *mut c_void,
    buffer: *mut c_void,
    capacity: u32,
) {
    if let Some(disk) = inner_from_ctx(disk_ctx)
        && !buffer.is_null()
        && capacity != 0
    {
        // SAFETY: AK releases only slots whose ownership was not transferred.
        let slot = unsafe { take_slot(buffer, capacity) };
        let mut state = lock_state(disk);
        if state.slot_pool.len() < MAX_SLOT_BUFFERS {
            state.slot_pool.push(slot);
        }
    }
}

unsafe extern "C" fn cb_stage_write(
    disk_ctx: *mut c_void,
    op: *const AkWriteOp,
    slot_buffer: *mut c_void,
    slot_capacity: u32,
    data_buffer: *const c_void,
    data_length: u32,
    out_replacement_buffer: *mut *mut c_void,
) -> AkStatus {
    if op.is_null() || out_replacement_buffer.is_null() {
        return AK_STATUS_INVALID_PARAMETER;
    }
    // SAFETY: out_replacement_buffer is non-null and writable per the C contract.
    unsafe {
        *out_replacement_buffer = std::ptr::null_mut();
    }
    // SAFETY: op is non-null and points to an AK_WRITE_OP valid for this callback.
    let op = unsafe { *op };
    if op.DataLength != data_length {
        return AK_STATUS_INVALID_PARAMETER;
    }
    let Some(inner) = inner_from_ctx(disk_ctx) else {
        return AK_STATUS_INVALID_PARAMETER;
    };
    let Some(start) = (data_buffer as usize).checked_sub(slot_buffer as usize) else {
        return AK_STATUS_INVALID_PARAMETER;
    };
    let len = data_length as usize;
    if slot_buffer.is_null()
        || data_buffer.is_null()
        || len == 0
        || start
            .checked_add(len)
            .is_none_or(|end| end > slot_capacity as usize)
    {
        return AK_STATUS_INVALID_PARAMETER;
    }
    // No replacement needed. AK retains the original on every error path.
    match inner.stage_write_fragment(
        op.EventId,
        op.Seq,
        op.TotalSeq,
        op.OffsetBytes,
        data_length,
        || {
            // SAFETY: called once after final admission, with the validated slot range.
            SlotData::new(unsafe { take_slot(slot_buffer, slot_capacity) }, start, len)
        },
    ) {
        Ok(()) => AK_STATUS_SUCCESS,
        Err(status) => status,
    }
}

unsafe extern "C" fn cb_on_event(
    disk_ctx: *mut c_void,
    event_record: *const AkDiskEvent,
) -> AkEventResult {
    if event_record.is_null() {
        return AkEventResult::NotHandled;
    }
    // SAFETY: event_record is non-null and points to an AK_DISK_EVENT valid for this callback.
    let event = unsafe { *event_record };
    let Some(inner) = inner_from_ctx(disk_ctx) else {
        return AkEventResult::Failed;
    };
    match event.Type {
        AkDiskEventType::DeviceRemoved => inner.handle_device_removed(),
        AkDiskEventType::StopRequest => inner.handle_stop_request(event.Flags),
        AkDiskEventType::StopResult => inner.handle_stop_result(event.Flags, event.Status),
        AkDiskEventType::Reserved0 => AkEventResult::NotHandled,
    }
}

unsafe extern "C" fn cb_write_event_finished(
    disk_ctx: *mut c_void,
    event_id: u64,
    status: AkStatus,
) {
    if let Some(inner) = inner_from_ctx(disk_ctx) {
        inner.write_event_finished(event_id, status);
    }
}

unsafe extern "C" fn cb_read_source(
    disk_ctx: *mut c_void,
    op: *const AkReadOp,
    out_source: *mut *const c_void,
    out_data_length: *mut u32,
) -> AkStatus {
    if op.is_null() || out_source.is_null() || out_data_length.is_null() {
        return AK_STATUS_INVALID_PARAMETER;
    }
    // SAFETY: op is non-null and points to an AK_READ_OP valid for this callback.
    let op = unsafe { *op };
    let Some(inner) = inner_from_ctx(disk_ctx) else {
        return AK_STATUS_INVALID_PARAMETER;
    };
    match inner.read_source(op.OffsetBytes, op.DataLength as usize) {
        Ok(pointer) => {
            // SAFETY: both output pointers are non-null and writable per the C contract.
            unsafe {
                *out_source = pointer.cast::<c_void>();
                *out_data_length = op.DataLength;
            }
            AK_STATUS_SUCCESS
        }
        Err(status) => status,
    }
}

unsafe extern "C" fn cb_release_read_sources(disk_ctx: *mut c_void, lease_count: u32) {
    if let Some(inner) = inner_from_ctx(disk_ctx) {
        inner.release_read_sources(lease_count);
    }
}

unsafe extern "C" fn cb_write_target(
    disk_ctx: *mut c_void,
    op: *const AkWriteOp,
    out_target: *mut *mut c_void,
) -> AkStatus {
    if op.is_null() || out_target.is_null() {
        return AK_STATUS_INVALID_PARAMETER;
    }
    // SAFETY: op is non-null and points to an AK_WRITE_OP valid for this callback.
    let op = unsafe { *op };
    let Some(inner) = inner_from_ctx(disk_ctx) else {
        return AK_STATUS_INVALID_PARAMETER;
    };
    match inner.write_target(op.OffsetBytes, op.DataLength as usize) {
        Ok(pointer) => {
            // SAFETY: out_target is non-null and writable per the C contract.
            unsafe {
                *out_target = pointer.cast::<c_void>();
            }
            AK_STATUS_SUCCESS
        }
        Err(status) => status,
    }
}

unsafe extern "C" fn cb_release_write_targets(disk_ctx: *mut c_void, target_count: u32) {
    if let Some(inner) = inner_from_ctx(disk_ctx) {
        inner.release_write_targets(target_count);
    }
}
