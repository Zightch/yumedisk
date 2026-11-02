use std::ffi::c_void;
use std::mem::ManuallyDrop;
use std::sync::atomic::Ordering;
use std::sync::{Arc, RwLock};
use std::time::Instant;

use crate::appkernel;

use super::format::{append_log_inner, format_status_hex, wide_from_text};
use super::model::{DiskRuntime, Inner};
use super::staging::{
    read_lock_when_media_is_ready, take_slot_buffer, take_slot_buffer_counted,
    wait_for_staging_space,
};
use super::{
    BackendContext, PROBE_STAGE_CALLS, PROBE_STAGE_LOCK_US, PROBE_STAGE_POOL_MISS, PROBE_STAGE_US,
    PROBE_STAGE_WAIT_US, SLOT_BUFFER_POOL_MAX, probe_add, probe_us,
};

pub(super) unsafe extern "C" fn appkernel_log_callback(
    log_ctx: *mut c_void,
    level: i32,
    text: *const i8,
) {
    if log_ctx.is_null() {
        return;
    }
    // SAFETY: log_ctx is passed from BackendContext::open as Arc<Inner> pointee address and remains valid until close.
    let inner = unsafe { &*(log_ctx as *const Inner) };
    let wide_text = wide_from_text(text);
    append_log_inner(inner, format!("[AppKernel][{}] {}", level, wide_text));
}

pub(super) unsafe extern "C" fn host_read_bytes(
    disk_ctx: *mut c_void,
    op: *const appkernel::AkReadOp,
    out_buffer: *mut c_void,
    out_data_length: *mut u32,
) -> appkernel::AkStatus {
    if disk_ctx.is_null() || op.is_null() || out_buffer.is_null() || out_data_length.is_null() {
        return appkernel::AK_STATUS_INVALID_PARAMETER;
    }

    // SAFETY: pointers validated above and owned by AppKernel callback contract.
    let runtime = unsafe { &*(disk_ctx as *const RwLock<DiskRuntime>) };
    let op = unsafe { &*op };
    if op.data_length == 0 {
        unsafe { *out_data_length = 0 };
        return appkernel::AK_STATUS_SUCCESS;
    }

    let request_begin = op.offset_bytes;
    let request_end = request_begin.saturating_add(u64::from(op.data_length));
    let runtime_guard = read_lock_when_media_is_ready(runtime);
    if request_end < request_begin || request_end > runtime_guard.metadata.disk_size_bytes {
        unsafe { *out_data_length = 0 };
        return appkernel::AK_STATUS_INVALID_PARAMETER;
    }

    let buffer =
        unsafe { std::slice::from_raw_parts_mut(out_buffer as *mut u8, op.data_length as usize) };
    let Some(media) = runtime_guard.media.instance.as_ref() else {
        unsafe { *out_data_length = 0 };
        return appkernel::AK_STATUS_UNSUCCESSFUL;
    };

    if media.read_locked(request_begin, buffer).is_err() {
        unsafe { *out_data_length = 0 };
        return appkernel::AK_STATUS_UNSUCCESSFUL;
    }

    runtime_guard
        .staging
        .overlay_read_locked(request_begin, buffer);
    unsafe { *out_data_length = op.data_length };
    appkernel::AK_STATUS_SUCCESS
}

/// Hands one write-slot buffer to AppKernel. The host keeps ownership: the
/// buffer the miniport fills comes back through `stage_write` and becomes the
/// staging record itself, so its payload is never copied on the way to media.
pub(super) unsafe extern "C" fn host_acquire_write_slot_buffer(
    disk_ctx: *mut c_void,
    capacity: u32,
) -> *mut c_void {
    if disk_ctx.is_null() || capacity == 0 {
        return core::ptr::null_mut();
    }

    // SAFETY: disk_ctx is the runtime pointer handed to AkCreateDisk and lives as long as the disk.
    let runtime = unsafe { &*(disk_ctx as *const RwLock<DiskRuntime>) };
    let capacity = capacity as usize;
    let guard = runtime.read().expect("disk runtime poisoned");
    let mut pool = guard.slot_buffers.lock().expect("slot buffers poisoned");
    let buffer = take_slot_buffer(&mut pool, capacity);
    let buffer = core::mem::ManuallyDrop::new(buffer);
    buffer.as_ptr() as *mut c_void
}

pub(super) unsafe extern "C" fn host_release_write_slot_buffer(
    disk_ctx: *mut c_void,
    buffer: *mut c_void,
    capacity: u32,
) {
    if disk_ctx.is_null() || buffer.is_null() || capacity == 0 {
        return;
    }

    // SAFETY: the buffer came from host_acquire_write_slot_buffer, which leaked a
    // Vec<u8> of exactly `capacity` bytes.
    let buffer =
        unsafe { Vec::from_raw_parts(buffer as *mut u8, capacity as usize, capacity as usize) };
    // SAFETY: disk_ctx is the runtime pointer handed to AkCreateDisk.
    let runtime = unsafe { &*(disk_ctx as *const RwLock<DiskRuntime>) };
    let guard = runtime.read().expect("disk runtime poisoned");
    let mut pool = guard.slot_buffers.lock().expect("slot buffers poisoned");
    if pool.len() < SLOT_BUFFER_POOL_MAX {
        pool.push(buffer);
    }
}

pub(super) unsafe extern "C" fn host_stage_write(
    disk_ctx: *mut c_void,
    op: *const appkernel::AkWriteOp,
    slot_buffer: *mut c_void,
    slot_capacity: u32,
    data_buffer: *const c_void,
    data_length: u32,
    out_replacement_buffer: *mut *mut c_void,
) -> appkernel::AkStatus {
    if disk_ctx.is_null()
        || op.is_null()
        || slot_buffer.is_null()
        || slot_capacity == 0
        || out_replacement_buffer.is_null()
    {
        return appkernel::AK_STATUS_INVALID_PARAMETER;
    }

    // SAFETY: pointers validated above and owned by AppKernel callback contract.
    unsafe { *out_replacement_buffer = core::ptr::null_mut() };
    let probe_start = Instant::now();
    let runtime = unsafe { &*(disk_ctx as *const RwLock<DiskRuntime>) };
    let op = unsafe { &*op };
    let payload_offset = if data_buffer.is_null() {
        0
    } else {
        (data_buffer as usize).wrapping_sub(slot_buffer as usize)
    };

    wait_for_staging_space(runtime);
    probe_add(&PROBE_STAGE_WAIT_US, probe_us(probe_start.elapsed()));

    let probe_lock_start = Instant::now();
    let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
    probe_add(&PROBE_STAGE_LOCK_US, probe_us(probe_lock_start.elapsed()));
    let capacity = slot_capacity as usize;

    /* The slot needs a buffer for its next post before the store takes this
    one; take it from the pool first so the exclusive lock covers only the
    store update. */
    let (replacement, replacement_missed) = {
        let mut pool = runtime_guard
            .slot_buffers
            .lock()
            .expect("slot buffers poisoned");
        take_slot_buffer_counted(&mut pool, capacity)
    };
    if replacement_missed {
        probe_add(&PROBE_STAGE_POOL_MISS, 1);
    }

    // SAFETY: slot_buffer came from host_acquire_write_slot_buffer, which leaked
    // a Vec<u8> of exactly `capacity` bytes.
    let slot = unsafe { Vec::from_raw_parts(slot_buffer as *mut u8, capacity, capacity) };
    let payload_length = data_length as usize;

    let disk_size_bytes = runtime_guard.metadata.disk_size_bytes;
    let probe_status = match runtime_guard.staging.stage_write_locked(
        op,
        slot,
        payload_offset,
        payload_length,
        disk_size_bytes,
    ) {
        Ok(()) => {
            let replacement = core::mem::ManuallyDrop::new(replacement);
            unsafe { *out_replacement_buffer = replacement.as_ptr() as *mut c_void };
            *runtime_guard
                .backlog
                .pending
                .lock()
                .expect("staging backlog poisoned") += 1;
            runtime_guard
                .last_write_activity_ms
                .store(super::unix_time_ms(), Ordering::Relaxed);
            appkernel::AK_STATUS_SUCCESS
        }
        Err((status, slot)) => {
            /* Staging refused the write: the slot keeps its buffer and the
            replacement goes straight back to the pool. */
            core::mem::forget(slot);
            runtime_guard
                .slot_buffers
                .lock()
                .expect("slot buffers poisoned")
                .push(replacement);
            status
        }
    };
    drop(runtime_guard);
    probe_add(&PROBE_STAGE_CALLS, 1);
    probe_add(&PROBE_STAGE_US, probe_us(probe_start.elapsed()));
    probe_status
}

pub(super) unsafe extern "C" fn host_on_disk_event(
    disk_ctx: *mut c_void,
    event_record: *const appkernel::AkDiskEvent,
) {
    if disk_ctx.is_null() || event_record.is_null() {
        return;
    }

    // SAFETY: pointers are owned by the AppKernel callback contract for the duration of the call.
    let runtime = unsafe { &*(disk_ctx as *const RwLock<DiskRuntime>) };
    let event_record = unsafe { &*event_record };
    let inner = {
        let runtime_guard = runtime.read().expect("disk runtime poisoned");
        Arc::clone(&runtime_guard.inner)
    };
    let context = ManuallyDrop::new(BackendContext {
        inner: Arc::clone(&inner),
    });
    context.enqueue_disk_event(event_record);
    append_log_inner(
        &inner,
        format!(
            "[backend] disk event type=reserved0, target={}, status={}",
            event_record.target_id,
            format_status_hex(event_record.status)
        ),
    );
}

/// Points a read's ack straight at media memory so the miniport copies from
/// there instead of from the batch output buffer. Every success takes one lease
/// that `host_release_read_sources` returns once the command carrying the ack
/// has been submitted; a commit waits for the count to drain before it writes.
pub(super) unsafe extern "C" fn host_read_source(
    disk_ctx: *mut c_void,
    op: *const appkernel::AkReadOp,
    out_source: *mut *const c_void,
    out_data_length: *mut u32,
) -> appkernel::AkStatus {
    if disk_ctx.is_null() || op.is_null() || out_source.is_null() || out_data_length.is_null() {
        return appkernel::AK_STATUS_INVALID_PARAMETER;
    }

    // SAFETY: pointers validated above and owned by AppKernel callback contract.
    let runtime = unsafe { &*(disk_ctx as *const RwLock<DiskRuntime>) };
    let op = unsafe { &*op };
    let length = op.data_length as usize;
    if length == 0 {
        return appkernel::AK_STATUS_NOT_SUPPORTED;
    }

    let request_begin = op.offset_bytes;
    let request_end = request_begin.saturating_add(u64::from(op.data_length));
    let runtime_guard = read_lock_when_media_is_ready(runtime);
    if request_end < request_begin || request_end > runtime_guard.metadata.disk_size_bytes {
        /* Let read_bytes report the bad range; it owns that error text. */
        return appkernel::AK_STATUS_NOT_SUPPORTED;
    }

    if runtime_guard.staging.overlaps_locked(request_begin, length) {
        return appkernel::AK_STATUS_NOT_SUPPORTED;
    }

    let Some(media) = runtime_guard.media.instance.as_ref() else {
        return appkernel::AK_STATUS_UNSUCCESSFUL;
    };
    let Some(source) = media.source_ptr(request_begin, length) else {
        return appkernel::AK_STATUS_NOT_SUPPORTED;
    };

    runtime_guard.media_readers.fetch_add(1, Ordering::AcqRel);
    /* A direct write may copy into media when its ack is settled. The two sides
    cannot both win: whoever took the counter second sees the other one and
    backs out, so a handed-out source pointer never aliases that copy. */
    if runtime_guard.direct_writes.load(Ordering::Acquire) != 0 {
        let _ = runtime_guard.media_readers.fetch_update(
            Ordering::AcqRel,
            Ordering::Acquire,
            |count| Some(count.saturating_sub(1)),
        );
        return appkernel::AK_STATUS_NOT_SUPPORTED;
    }
    unsafe {
        *out_source = source as *const c_void;
        *out_data_length = op.data_length;
    }
    appkernel::AK_STATUS_SUCCESS
}

pub(super) unsafe extern "C" fn host_release_read_sources(disk_ctx: *mut c_void, lease_count: u32) {
    if disk_ctx.is_null() || lease_count == 0 {
        return;
    }

    // SAFETY: pointers validated above and owned by AppKernel callback contract.
    let runtime = unsafe { &*(disk_ctx as *const RwLock<DiskRuntime>) };
    let runtime_guard = runtime.read().expect("disk runtime poisoned");
    let _ =
        runtime_guard
            .media_readers
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |count| {
                Some(count.saturating_sub(lease_count as usize))
            });
}

/// Write-side mirror of `host_read_source`: hands the miniport the media
/// address for one write fragment so it copies the payload straight into media
/// while settling the ack. Every success holds the range against new read
/// leases; `host_release_write_targets` drops the hold once the post carrying
/// those acks has completed.
pub(super) unsafe extern "C" fn host_write_target(
    disk_ctx: *mut c_void,
    op: *const appkernel::AkWriteOp,
    out_target: *mut *mut c_void,
) -> appkernel::AkStatus {
    if disk_ctx.is_null() || op.is_null() || out_target.is_null() {
        return appkernel::AK_STATUS_INVALID_PARAMETER;
    }
    // SAFETY: pointers validated above and owned by AppKernel callback contract.
    unsafe { *out_target = core::ptr::null_mut() };

    let runtime = unsafe { &*(disk_ctx as *const RwLock<DiskRuntime>) };
    let op = unsafe { &*op };
    let length = op.data_length as usize;
    if length == 0 {
        return appkernel::AK_STATUS_NOT_SUPPORTED;
    }

    let begin = op.offset_bytes;
    let end = begin.saturating_add(u64::from(op.data_length));
    let runtime_guard = read_lock_when_media_is_ready(runtime);
    if end < begin || end > runtime_guard.metadata.disk_size_bytes {
        return appkernel::AK_STATUS_NOT_SUPPORTED;
    }

    /* A staged record for the same range has not reached media yet; commit wins
    so the caller's later command observes the same order it would have. */
    if runtime_guard.staging.overlaps_locked(begin, length) {
        return appkernel::AK_STATUS_NOT_SUPPORTED;
    }

    let Some(media) = runtime_guard.media.instance.as_ref() else {
        return appkernel::AK_STATUS_UNSUCCESSFUL;
    };
    let Some(target) = media.target_ptr(begin, length) else {
        return appkernel::AK_STATUS_NOT_SUPPORTED;
    };

    runtime_guard.direct_writes.fetch_add(1, Ordering::AcqRel);
    /* Same gate as `host_read_source`, from the other side: whoever took its
    counter second sees the other one and backs out, so a handed-out source
    pointer never aliases this copy. */
    if runtime_guard.media_readers.load(Ordering::Acquire) != 0 {
        let _ = runtime_guard.direct_writes.fetch_update(
            Ordering::AcqRel,
            Ordering::Acquire,
            |count| Some(count.saturating_sub(1)),
        );
        return appkernel::AK_STATUS_NOT_SUPPORTED;
    }

    unsafe { *out_target = target as *mut c_void };
    appkernel::AK_STATUS_SUCCESS
}

pub(super) unsafe extern "C" fn host_release_write_targets(
    disk_ctx: *mut c_void,
    target_count: u32,
) {
    if disk_ctx.is_null() || target_count == 0 {
        return;
    }

    // SAFETY: pointers validated above and owned by AppKernel callback contract.
    let runtime = unsafe { &*(disk_ctx as *const RwLock<DiskRuntime>) };
    let runtime_guard = runtime.read().expect("disk runtime poisoned");
    let _ =
        runtime_guard
            .direct_writes
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |count| {
                Some(count.saturating_sub(target_count as usize))
            });
}

pub(super) const AK_DISK_OPS: appkernel::AkDiskOps = appkernel::AkDiskOps {
    read_bytes: Some(host_read_bytes),
    acquire_write_slot_buffer: Some(host_acquire_write_slot_buffer),
    release_write_slot_buffer: Some(host_release_write_slot_buffer),
    stage_write: Some(host_stage_write),
    on_event: Some(host_on_disk_event),
    read_source: Some(host_read_source),
    release_read_sources: Some(host_release_read_sources),
    write_target: Some(host_write_target),
    release_write_targets: Some(host_release_write_targets),
};
