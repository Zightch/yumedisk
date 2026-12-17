use std::ffi::c_void;
use std::mem::ManuallyDrop;
use std::sync::atomic::Ordering;
use std::sync::{Arc, RwLock};

use crate::appkernel;

use super::disks::PendingStop;
use super::format::{
    append_log_inner, disk_event_type_to_text, format_status_hex, wide_from_text,
};
use super::model::{DiskRuntime, Inner};
use super::staging::{
    acquire_media_read_lease, read_lock_when_media_is_ready, reject_disk_runtime_staging,
    take_slot_buffer, take_slot_buffer_counted, wait_for_staging_space,
};
use super::{BackendContext, SLOT_BUFFER_POOL_MAX, STOP_ADOPT_TIMEOUT};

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
    /* 读锁只覆盖“校验范围 + 拷贝媒体句柄”这一小段。`read_locked` 对网络媒体
    会在重连时进入没有 deadline 的 `wait_for_binding`，锁一旦跨过这次外部
    I/O，卸载/退出就拿不到 `runtime.write()`，读回调本身也永远不返回。 */
    let (media, direct_write_capable) = {
        let runtime_guard = read_lock_when_media_is_ready(runtime);
        if request_end < request_begin || request_end > runtime_guard.metadata.disk_size_bytes {
            unsafe { *out_data_length = 0 };
            return appkernel::AK_STATUS_INVALID_PARAMETER;
        }

        let Some(media) = runtime_guard.media.instance.clone() else {
            unsafe { *out_data_length = 0 };
            return appkernel::AK_STATUS_UNSUCCESSFUL;
        };
        (media, runtime_guard.direct_write_capable)
    };

    let buffer =
        unsafe { std::slice::from_raw_parts_mut(out_buffer as *mut u8, op.data_length as usize) };

    /* 本次拷贝也必须和直写互斥：`target_ptr` 把同一段媒体内存交给微端口，
    微端口在结算 ack 时经裸指针写入；`read_locked` 若同时用 `RwLock::read`
    读这段内存，就是同一区间的并发读写。租约只覆盖这次拷贝，网络读继续在
    锁外进行（网络媒体没有 `target_ptr`，根本不进入这段握手）。 */
    let read_lease = if direct_write_capable {
        match acquire_media_read_lease(runtime) {
            Some(lease) => Some(lease),
            None => {
                unsafe { *out_data_length = 0 };
                return appkernel::AK_STATUS_UNSUCCESSFUL;
            }
        }
    } else {
        None
    };

    /* 锁外读媒体。读期间发生的 commit 可能让这次读看到 commit 前的字节，
    这是并发读写允许的语义；关键是不让锁跨越外部 I/O。 */
    let read_result = media.read_locked(request_begin, buffer);
    drop(read_lease);

    if read_result.is_err() {
        unsafe { *out_data_length = 0 };
        return appkernel::AK_STATUS_UNSUCCESSFUL;
    }

    /* 读完成后重新取锁应用 staging overlay：读期间新 stage 的写（以及还没
    提交的旧写）仍要覆盖媒体字节，顺序与提交线程的 take_record 保持一致。 */
    {
        let runtime_guard = read_lock_when_media_is_ready(runtime);
        runtime_guard
            .staging
            .overlay_read_locked(request_begin, buffer);
    }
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
    let runtime = unsafe { &*(disk_ctx as *const RwLock<DiskRuntime>) };
    let op = unsafe { &*op };
    let payload_offset = if data_buffer.is_null() {
        0
    } else {
        (data_buffer as usize).wrapping_sub(slot_buffer as usize)
    };

    wait_for_staging_space(runtime);

    let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
    /* close() has already stopped the commit thread down to its drain; a record
    accepted here would never reach media. Refuse it while the slot buffer
    stays with AppKernel, which returns it through release_write_slot_buffer.
    A disk that is being removed refuses new writes for the same reason: its
    media is about to be released. */
    if runtime_guard.inner.closing.load(Ordering::Acquire)
        || runtime_guard.lifecycle.removing
    {
        return appkernel::AK_STATUS_UNSUCCESSFUL;
    }
    let capacity = slot_capacity as usize;

    /* The slot needs a buffer for its next post before the store takes this
    one; take it from the pool first so the exclusive lock covers only the
    store update. */
    let (replacement, _replacement_missed) = {
        let mut pool = runtime_guard
            .slot_buffers
            .lock()
            .expect("slot buffers poisoned");
        take_slot_buffer_counted(&mut pool, capacity)
    };

    // SAFETY: slot_buffer came from host_acquire_write_slot_buffer, which leaked
    // a Vec<u8> of exactly `capacity` bytes.
    let slot = unsafe { Vec::from_raw_parts(slot_buffer as *mut u8, capacity, capacity) };
    let payload_length = data_length as usize;

    let disk_size_bytes = runtime_guard.metadata.disk_size_bytes;
    match runtime_guard.staging.stage_write_locked(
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
    }
}

pub(super) unsafe extern "C" fn host_on_disk_event(
    disk_ctx: *mut c_void,
    event_record: *const appkernel::AkDiskEvent,
) -> i32 {
    if disk_ctx.is_null() || event_record.is_null() {
        return appkernel::AkEventResult::NotHandled as i32;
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

    let event_device_id = {
        let guard = runtime.read().expect("disk runtime poisoned");
        guard.metadata.device_id
    };

    /* StopRequest 只做可逆准备：把 staging 连同介质实例取到 pending_stops，
       保持原样等 StopResult。StopResult 成功才进入原两步写回并把 removal 交给
       DeviceRemoved；失败则把记录按正常写路径落回介质并恢复挂载上下文。
       DeviceRemoved 是句柄最后一次使用；宿主清理仍走正常 remove 路径。 */
    let mut result = appkernel::AkEventResult::NotHandled as i32;
    match event_record.event_type {
        appkernel::AkDiskEventType::StopRequest => {
            /* Lab-only boundary hooks: exercise the host side of the event
               contract without changing the normal path. */
            if std::env::var_os("YUMEDISK_TEST_REJECT_STOP").is_some() {
                result = appkernel::AkEventResult::NotHandled as i32;
                append_log_inner(
                    &inner,
                    format!(
                        "[backend] test hook: rejecting StopRequest devid={} attempt={}",
                        event_device_id, event_record.flags
                    ),
                );
                context.enqueue_disk_event(event_record, event_device_id);
                return result;
            }
            if std::env::var_os("YUMEDISK_TEST_SKIP_TAKE").is_some() {
                result = appkernel::AkEventResult::Handled as i32;
                append_log_inner(
                    &inner,
                    format!(
                        "[backend] test hook: skipping staging takeover devid={} attempt={}",
                        event_device_id, event_record.flags
                    ),
                );
                context.enqueue_disk_event(event_record, event_device_id);
                return result;
            }

            if inner.closing.load(Ordering::Acquire) {
                result = appkernel::AkEventResult::Failed as i32;
            } else {
                let taken = context
                    .take_managed_disk_staging(event_device_id, STOP_ADOPT_TIMEOUT);
                if let Some(pending) = taken {
                    inner
                        .pending_stops
                        .lock()
                        .expect("pending stops poisoned")
                        .insert(
                            event_device_id,
                            PendingStop {
                                attempt: event_record.flags,
                                pending,
                            },
                        );
                    result = appkernel::AkEventResult::Handled as i32;
                } else {
                    result = appkernel::AkEventResult::Failed as i32;
                }
            }
        }
        appkernel::AkDiskEventType::StopResult => {
            let stop = {
                let mut stops = inner
                    .pending_stops
                    .lock()
                    .expect("pending stops poisoned");
                match stops.get(&event_device_id) {
                    Some(pending) if pending.attempt == event_record.flags => {
                        stops.remove(&event_device_id)
                    }
                    _ => None,
                }
            };
            match stop {
                Some(stop) => {
                    let result_inner = Arc::clone(&inner);
                    let attempt = event_record.flags;
                    let status = event_record.status;
                    let pending = stop.pending;
                    std::thread::spawn(move || {
                        /* 临时 BackendContext 只能借用 Inner，不能触发 Drop：
                           BackendContext 的 Drop 是进程退出路径，会把整个会话
                           标记为 closing。 */
                        let writeback_context = ManuallyDrop::new(BackendContext {
                            inner: result_inner,
                        });
                        if status == appkernel::AK_STATUS_SUCCESS {
                            append_log_inner(
                                &writeback_context.inner,
                                format!(
                                    "[backend] stop committed devid={}, attempt={}",
                                    event_device_id, attempt
                                ),
                            );
                            let _ = pending.finish(&writeback_context, true);
                        } else {
                            append_log_inner(
                                &writeback_context.inner,
                                format!(
                                    "[backend] stop rollback devid={}, attempt={}, status={}",
                                    event_device_id,
                                    attempt,
                                    format_status_hex(status)
                                ),
                            );
                            pending.rollback(&writeback_context);
                        }
                    });
                }
                None => {
                    append_log_inner(
                        &inner,
                        format!(
                            "[backend] stop result without pending preparation devid={}, attempt={}",
                            event_device_id, event_record.flags
                        ),
                    );
                }
            }
            result = appkernel::AkEventResult::Handled as i32;
        }
        appkernel::AkDiskEventType::DeviceRemoved => {
            result = appkernel::AkEventResult::Handled as i32;
        }
        _ => {}
    }

    context.enqueue_disk_event(event_record, event_device_id);
    append_log_inner(
        &inner,
        format!(
            "[backend] disk event type={}, devid={}, status={}",
            disk_event_type_to_text(event_record.event_type),
            event_device_id,
            format_status_hex(event_record.status)
        ),
    );
    result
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

    runtime_guard.media_readers.fetch_add(1, Ordering::SeqCst);
    /* A direct write may copy into media when its ack is settled. The two sides
    cannot both win: whoever took the counter second sees the other one and
    backs out, so a handed-out source pointer never aliases that copy. SeqCst on
    both the add and the load is what makes the two-counter handshake exclude
    both sides on every target, not just on x86. */
    if runtime_guard.direct_writes.load(Ordering::SeqCst) != 0 {
        let _ = runtime_guard.media_readers.try_update(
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
            .try_update(Ordering::AcqRel, Ordering::Acquire, |count| {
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
    /* Closing or removing: no new direct write may start, or its copy could
    outlive the media instance the teardown path is about to release. AppKernel
    falls back to stage_write, which the same state also refuses, so the
    fragment fails instead of being acknowledged and lost. */
    if runtime_guard.inner.closing.load(Ordering::Acquire)
        || runtime_guard.lifecycle.removing
    {
        return appkernel::AK_STATUS_NOT_SUPPORTED;
    }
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

    runtime_guard.direct_writes.fetch_add(1, Ordering::SeqCst);
    /* Same gate as `host_read_source`, from the other side: whoever took its
    counter second sees the other one and backs out, so a handed-out source
    pointer never aliases this copy. See `host_read_source` for why both checks
    are SeqCst. */
    if runtime_guard.media_readers.load(Ordering::SeqCst) != 0 {
        let _ = runtime_guard.direct_writes.try_update(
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
            .try_update(Ordering::AcqRel, Ordering::Acquire, |count| {
                Some(count.saturating_sub(target_count as usize))
            });
}

pub(super) unsafe extern "C" fn host_write_event_finished(
    disk_ctx: *mut c_void,
    event_id: u64,
    status: appkernel::AkStatus,
) {
    if disk_ctx.is_null() || event_id == 0 {
        return;
    }

    // SAFETY: disk_ctx is the runtime pointer handed to AkCreateDisk.
    let runtime = unsafe { &*(disk_ctx as *const RwLock<DiskRuntime>) };
    let (inner, device_id) = {
        let guard = runtime.read().expect("disk runtime poisoned");
        let device_id = guard.metadata.device_id;
        (Arc::clone(&guard.inner), device_id)
    };
    let context = ManuallyDrop::new(BackendContext { inner });

    let Some(disk_runtime) = context.find_disk_runtime(device_id) else {
        return;
    };

    if status == appkernel::AK_STATUS_SUCCESS {
        /* Every seq of the event was acked; commit its staged fragments.
           The commit thread keeps this off the AppKernel write worker. */
        context.enqueue_commit_event(disk_runtime, device_id, event_id);
    } else {
        /* No further fragment will arrive: drop whatever staging exists. */
        reject_disk_runtime_staging(&disk_runtime, event_id);
    }
}

pub(super) const AK_DISK_OPS: appkernel::AkDiskOps = appkernel::AkDiskOps {
    read_bytes: Some(host_read_bytes),
    acquire_write_slot_buffer: Some(host_acquire_write_slot_buffer),
    release_write_slot_buffer: Some(host_release_write_slot_buffer),
    stage_write: Some(host_stage_write),
    on_event: Some(host_on_disk_event),
    write_event_finished: Some(host_write_event_finished),
    read_source: Some(host_read_source),
    release_read_sources: Some(host_release_read_sources),
    write_target: Some(host_write_target),
    release_write_targets: Some(host_release_write_targets),
};
