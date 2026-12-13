use core::ffi::c_char;
use core::ffi::c_void;

pub const YUMEDISK_MAX_TARGETS: u32 = 255;
pub const YUMEDISK_MIN_TARGET_ID: u32 = 0;
pub const YUMEDISK_MAX_USABLE_TARGET_ID: u32 = 254;
pub const YUMEDISK_FRIENDLY_NAME_MAX_CHARS: usize = 128;

pub type AkStatus = i32;
pub const AK_STATUS_SUCCESS: AkStatus = 0x0000_0000;
/* NTSTATUS STATUS_REVISION_MISMATCH：KMDF 在子适配器启动时发现 SCSI 版本不一致。 */
pub const STATUS_REVISION_MISMATCH: AkStatus = 0xC0000059u32 as i32;
pub const AK_STATUS_UNSUCCESSFUL: AkStatus = 0xC000_0001u32 as i32;
pub const AK_STATUS_NO_MORE_ENTRIES: AkStatus = 0x8000_001Au32 as i32;
pub const AK_STATUS_INVALID_PARAMETER: AkStatus = 0xC000_000Du32 as i32;
pub const AK_STATUS_NOT_FOUND: AkStatus = 0xC000_0225u32 as i32;
pub const AK_STATUS_TIMEOUT: AkStatus = 0x0000_0102;
pub const AK_STATUS_DEVICE_NOT_READY: AkStatus = 0xC000_00A3u32 as i32;
pub const AK_STATUS_DEVICE_BUSY: AkStatus = 0x8000_0011u32 as i32;
pub const AK_STATUS_NOT_SUPPORTED: AkStatus = 0xC000_00BBu32 as i32;
#[allow(dead_code)]
pub const AK_STATUS_DELETE_PENDING: AkStatus = 0xC000_0056u32 as i32;
#[allow(dead_code)]
pub const AK_STATUS_SHARING_VIOLATION: AkStatus = 0xC000_0043u32 as i32;
#[allow(dead_code)]
pub const AK_STATUS_CANCELLED: AkStatus = 0xC000_0120u32 as i32;
#[allow(dead_code)]
pub const AK_STATUS_INSUFFICIENT_RESOURCES: AkStatus = 0xC000_009Au32 as i32;
#[allow(dead_code)]
pub const AK_STATUS_ALREADY_EXISTS: AkStatus = 0xC000_0035u32 as i32;

/// 32-bit opaque handles; zero is never valid.
pub type AkSessionHandle = u32;
pub type AkDiskHandle = u32;

#[repr(C)]
#[allow(dead_code)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AkEventResult {
    Handled = 0,
    NotHandled = 1,
    Failed = 2,
}

#[repr(C)]
#[allow(dead_code)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AkLifecycleState {
    Init = 0,
    Starting = 1,
    Running = 2,
    Removing = 3,
    Closing = 4,
    Closed = 5,
    Broken = 6,
}

#[repr(C)]
#[allow(dead_code)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AkResponseType {
    DiskOnline = 0,
    DiskRemoved = 1,
}

#[repr(C)]
#[allow(dead_code)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AkSessionNoticeType {
    Broken = 0,
}

#[repr(C)]
#[allow(dead_code)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AkDiskEventType {
    Reserved0 = 0,
    DeviceRemoved = 1,
    StopRequest = 2,
}

pub type AkLogFn = unsafe extern "C" fn(log_ctx: *mut c_void, level: i32, text: *const c_char);

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AkOpenParams {
    pub initial_response_queue_capacity: u32,
    pub initial_session_notice_queue_capacity: u32,
    pub log_fn: Option<AkLogFn>,
    pub log_ctx: *mut c_void,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AkDiskParams {
    pub client_token: u32,
    pub sector_size: u32,
    pub disk_size_bytes: u64,
    pub queue_depth: u32,
    pub write_slot_bytes: u32,
    pub read_split_bytes: u32,
    pub read_worker_count: u16,
    pub write_worker_count: u16,
    pub ack_batch_max_ranges: u32,
    pub read_only: u32,
    pub page_delivery: u32,
    pub media_section: u64,
    pub friendly_name: [u16; YUMEDISK_FRIENDLY_NAME_MAX_CHARS],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AkReadOp {
    pub disk_runtime_id: u64,
    pub event_id: u64,
    pub lba: u64,
    pub offset_bytes: u64,
    pub block_count: u32,
    pub data_length: u32,
    pub flags: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AkWriteOp {
    pub disk_runtime_id: u64,
    pub event_id: u64,
    pub seq: u32,
    pub total_seq: u32,
    pub lba: u64,
    pub offset_bytes: u64,
    pub byte_offset_in_write: u32,
    pub data_length: u32,
    pub flags: u32,
}

pub type AkReadBytesFn = unsafe extern "C" fn(
    media_ctx: *mut c_void,
    op: *const AkReadOp,
    out_buffer: *mut c_void,
    out_data_length: *mut u32,
) -> AkStatus;

/// Hands the caller a buffer for one write slot. The same buffer is later
/// consumed by `stage_write`, so the payload travels from the SRB into the slot
/// and on into media without a staging copy.
pub type AkAcquireWriteSlotBufferFn =
    unsafe extern "C" fn(disk_ctx: *mut c_void, capacity: u32) -> *mut c_void;

pub type AkReleaseWriteSlotBufferFn =
    unsafe extern "C" fn(disk_ctx: *mut c_void, buffer: *mut c_void, capacity: u32);

/// Consumes `slot_buffer` on success and writes a replacement into
/// `out_replacement_buffer`; on any other status the buffer stays with the
/// caller.
pub type AkStageWriteFn = unsafe extern "C" fn(
    disk_ctx: *mut c_void,
    op: *const AkWriteOp,
    slot_buffer: *mut c_void,
    slot_capacity: u32,
    data_buffer: *const c_void,
    data_length: u32,
    out_replacement_buffer: *mut *mut c_void,
) -> AkStatus;

pub type AkOnDiskEventFn =
    unsafe extern "C" fn(disk_ctx: *mut c_void, event_record: *const AkDiskEvent) -> i32;

/// Called exactly once when a write event reaches a terminal state. Success
/// means every seq was acked and the event's staging must be committed; any
/// other status means no further fragment will arrive and it must be dropped.
pub type AkWriteEventFinishedFn =
    unsafe extern "C" fn(disk_ctx: *mut c_void, event_id: u64, status: AkStatus);

/// Hands back a pointer to media bytes that the miniport may copy straight into
/// the read's SRB, taking one lease per successful call. Returns
/// `AK_STATUS_NOT_SUPPORTED` when the caller has to copy through `read_bytes`.
pub type AkReadSourceFn = unsafe extern "C" fn(
    disk_ctx: *mut c_void,
    op: *const AkReadOp,
    out_source: *mut *const c_void,
    out_data_length: *mut u32,
) -> AkStatus;

pub type AkReleaseReadSourcesFn =
    unsafe extern "C" fn(disk_ctx: *mut c_void, lease_count: u32);

/// Write-side mirror of `AkReadSourceFn`: hands back the media address this
/// fragment belongs at so the miniport can copy the payload straight into it
/// when it settles the ack. Returns `AK_STATUS_NOT_SUPPORTED` when the caller
/// has to go through `stage_write`.
pub type AkWriteTargetFn = unsafe extern "C" fn(
    disk_ctx: *mut c_void,
    op: *const AkWriteOp,
    out_target: *mut *mut c_void,
) -> AkStatus;

pub type AkReleaseWriteTargetsFn =
    unsafe extern "C" fn(disk_ctx: *mut c_void, target_count: u32);

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AkDiskOps {
    pub read_bytes: Option<AkReadBytesFn>,
    pub acquire_write_slot_buffer: Option<AkAcquireWriteSlotBufferFn>,
    pub release_write_slot_buffer: Option<AkReleaseWriteSlotBufferFn>,
    pub stage_write: Option<AkStageWriteFn>,
    pub on_event: Option<AkOnDiskEventFn>,
    pub write_event_finished: Option<AkWriteEventFinishedFn>,
    pub read_source: Option<AkReadSourceFn>,
    pub release_read_sources: Option<AkReleaseReadSourcesFn>,
    pub write_target: Option<AkWriteTargetFn>,
    pub release_write_targets: Option<AkReleaseWriteTargetsFn>,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AkDiskEvent {
    pub event_type: AkDiskEventType,
    pub disk_runtime_id: u64,
    pub flags: u32,
    pub status: AkStatus,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AkResponse {
    pub response_type: AkResponseType,
    pub disk_handle: u32,
    pub client_token: u32,
    pub disk_runtime_id: u64,
    pub event_id: u64,
    pub total_seq: u32,
    pub flags: u32,
    pub status: AkStatus,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AkSessionNotice {
    pub notice_type: AkSessionNoticeType,
    pub flags: u32,
    pub status: AkStatus,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AkSessionState {
    pub lifecycle: AkLifecycleState,
    pub session_id: u64,
    pub heartbeat_running: u8,
    pub transport_ready: u8,
    pub disk_count: u32,
    pub appkernel_version_be: u32,
    pub kmdf_version_be: u32,
    pub last_error: AkStatus,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AkDiskState {
    pub lifecycle: AkLifecycleState,
    pub disk_runtime_id: u64,
    pub read_workers_running: u8,
    pub write_workers_running: u8,
    pub last_error: AkStatus,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct AkDiskWaitState {
    pub stage: u32,
    pub disk_handle: u32,
    pub client_token: u32,
    pub generation: u32,
    pub stage_start_tick: u64,
    pub stage_elapsed_ms: u64,
    pub host_callbacks_active: u32,
    pub workers_total: u32,
    pub workers_remaining: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct AkSessionStats {
    pub heartbeat_sent: u64,
    pub command_failures: u64,
    pub protocol_failures: u64,
    pub responses_queued: u64,
    pub responses_dropped: u64,
    pub session_notices_queued: u64,
    pub session_notices_dropped: u64,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AkComponentVersions {
    pub appkernel_version_be: u32,
    pub kmdf_version_be: u32,
}

unsafe extern "C" {
    pub fn AkOpen(params: *const AkOpenParams, out_session: *mut AkSessionHandle) -> AkStatus;
    pub fn AkClose(session: AkSessionHandle);
    pub fn AkQueryComponentVersions(out_versions: *mut AkComponentVersions) -> AkStatus;
    pub fn AkQuerySessionState(session: AkSessionHandle, out_state: *mut AkSessionState)
    -> AkStatus;
    pub fn AkQuerySessionStats(session: AkSessionHandle, out_stats: *mut AkSessionStats)
    -> AkStatus;
    pub fn AkWaitResponse(
        session: AkSessionHandle,
        timeout_ms: u32,
        out_response: *mut AkResponse,
    ) -> AkStatus;
    pub fn AkPollResponse(session: AkSessionHandle, out_response: *mut AkResponse) -> AkStatus;
    #[allow(dead_code)]
    pub fn AkWaitSessionNotice(
        session: AkSessionHandle,
        timeout_ms: u32,
        out_notice: *mut AkSessionNotice,
    ) -> AkStatus;
    pub fn AkPollSessionNotice(
        session: AkSessionHandle,
        out_notice: *mut AkSessionNotice,
    ) -> AkStatus;
    pub fn AkCreateDisk(
        session: AkSessionHandle,
        params: *const AkDiskParams,
        disk_ops: *const AkDiskOps,
        disk_ctx: *mut c_void,
        out_disk: *mut AkDiskHandle,
    ) -> AkStatus;
    pub fn AkRemoveDisk(disk: AkDiskHandle) -> AkStatus;
    pub fn AkNotifyDiskDataChanged(disk: AkDiskHandle) -> AkStatus;
    pub fn AkQueryDiskState(disk: AkDiskHandle, out_state: *mut AkDiskState) -> AkStatus;
    pub fn AkQueryDiskWaitState(
        disk: AkDiskHandle,
        out_state: *mut AkDiskWaitState,
    ) -> AkStatus;
}
