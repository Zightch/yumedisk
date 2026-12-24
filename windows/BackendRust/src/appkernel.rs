//! `AppKernel` 0.1.2.2 C ABI declarations and the internal backend boundary.
#![allow(non_snake_case, dead_code)]

use std::ffi::{c_char, c_void};

include!(concat!(env!("OUT_DIR"), "/yumedisk_proto_consts.rs"));

/// `LONG` in the frozen C header.
pub(crate) type AkStatus = i32;

pub(crate) const AK_STATUS_SUCCESS: AkStatus = 0x0000_0000;
pub(crate) const AK_STATUS_UNSUCCESSFUL: AkStatus = 0xC000_0001u32 as i32;
pub(crate) const AK_STATUS_TIMEOUT: AkStatus = 0x0000_0102;
pub(crate) const AK_STATUS_NO_MORE_ENTRIES: AkStatus = 0x8000_001Au32 as i32;
pub(crate) const AK_STATUS_INVALID_PARAMETER: AkStatus = 0xC000_000Du32 as i32;
pub(crate) const AK_STATUS_ACCESS_DENIED: AkStatus = 0xC000_0022u32 as i32;
pub(crate) const AK_STATUS_NOT_FOUND: AkStatus = 0xC000_0225u32 as i32;
pub(crate) const AK_STATUS_NOT_SUPPORTED: AkStatus = 0xC000_00BBu32 as i32;
pub(crate) const AK_STATUS_INSUFFICIENT_RESOURCES: AkStatus = 0xC000_009Au32 as i32;
pub(crate) const AK_STATUS_DEVICE_NOT_READY: AkStatus = 0xC000_00A3u32 as i32;
pub(crate) const AK_STATUS_ALREADY_EXISTS: AkStatus = 0xC000_0035u32 as i32;
pub(crate) const AK_STATUS_CANCELLED: AkStatus = 0xC000_0120u32 as i32;
pub(crate) const AK_STATUS_DEVICE_BUSY: AkStatus = 0x8000_0011u32 as i32;
pub(crate) const AK_STATUS_DELETE_PENDING: AkStatus = 0xC000_0056u32 as i32;
pub(crate) const AK_STATUS_SHARING_VIOLATION: AkStatus = 0xC000_0043u32 as i32;
pub(crate) const AK_STATUS_REVISION_MISMATCH: AkStatus = 0xC000_0059u32 as i32;

pub(crate) const YUMEDISK_FRIENDLY_NAME_MAX_CHARS: usize = 128;

#[repr(i32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum AkLifecycleState {
    Init = 0,
    Starting = 1,
    Running = 2,
    Removing = 3,
    Closing = 4,
    Closed = 5,
    Broken = 6,
}

#[repr(i32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum AkResponseType {
    DiskOnline = 0,
    DiskRemoved = 1,
}

#[repr(i32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum AkSessionNoticeType {
    Broken = 0,
}

#[repr(i32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum AkDiskEventType {
    Reserved0 = 0,
    DeviceRemoved = 1,
    StopRequest = 2,
    StopResult = 3,
}

#[repr(i32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum AkEventResult {
    Handled = 0,
    NotHandled = 1,
    Failed = 2,
}

#[repr(i32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum AkDiskWaitStage {
    Idle = 0,
    RemoveDiskRetry = 1,
    StopWorkersJoin = 2,
    HostCallbackDrain = 3,
    StopWorkersRejoin = 4,
    SessionSweep = 5,
    Teardown = 6,
}

pub(crate) type AkLogFn =
    Option<unsafe extern "C" fn(log_ctx: *mut c_void, level: i32, text: *const c_char)>;

#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct AkOpenParams {
    pub InitialResponseQueueCapacity: u32,
    pub InitialSessionNoticeQueueCapacity: u32,
    pub LogFn: AkLogFn,
    pub LogCtx: *mut c_void,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct AkDiskParams {
    pub ClientToken: u32,
    pub SectorSize: u32,
    pub DiskSizeBytes: u64,
    pub QueueDepth: u32,
    pub WriteSlotBytes: u32,
    pub ReadWorkerCount: u16,
    pub WriteWorkerCount: u16,
    pub AckBatchMaxRanges: u32,
    pub ReadOnly: u32,
    pub PageDelivery: u32,
    pub MediaSection: u64,
    pub FriendlyName: [u16; YUMEDISK_FRIENDLY_NAME_MAX_CHARS],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct AkReadOp {
    pub DiskRuntimeId: u64,
    pub EventId: u64,
    pub Lba: u64,
    pub OffsetBytes: u64,
    pub BlockCount: u32,
    pub DataLength: u32,
    pub Flags: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct AkWriteOp {
    pub DiskRuntimeId: u64,
    pub EventId: u64,
    pub Seq: u32,
    pub TotalSeq: u32,
    pub Lba: u64,
    pub OffsetBytes: u64,
    pub ByteOffsetInWrite: u32,
    pub DataLength: u32,
    pub Flags: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct AkDiskEvent {
    pub Type: AkDiskEventType,
    pub DiskRuntimeId: u64,
    pub Flags: u32,
    pub Status: AkStatus,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct AkDiskOps {
    pub read_bytes: Option<
        unsafe extern "C" fn(
            disk_ctx: *mut c_void,
            op: *const AkReadOp,
            out_buffer: *mut c_void,
            out_data_length: *mut u32,
        ) -> AkStatus,
    >,
    pub acquire_write_slot_buffer:
        Option<unsafe extern "C" fn(disk_ctx: *mut c_void, capacity: u32) -> *mut c_void>,
    pub release_write_slot_buffer:
        Option<unsafe extern "C" fn(disk_ctx: *mut c_void, buffer: *mut c_void, capacity: u32)>,
    pub stage_write: Option<
        unsafe extern "C" fn(
            disk_ctx: *mut c_void,
            op: *const AkWriteOp,
            slot_buffer: *mut c_void,
            slot_capacity: u32,
            data_buffer: *const c_void,
            data_length: u32,
            out_replacement_buffer: *mut *mut c_void,
        ) -> AkStatus,
    >,
    pub on_event: Option<
        unsafe extern "C" fn(
            disk_ctx: *mut c_void,
            event_record: *const AkDiskEvent,
        ) -> AkEventResult,
    >,
    pub write_event_finished:
        Option<unsafe extern "C" fn(disk_ctx: *mut c_void, event_id: u64, status: AkStatus)>,
    pub read_source: Option<
        unsafe extern "C" fn(
            disk_ctx: *mut c_void,
            op: *const AkReadOp,
            out_source: *mut *const c_void,
            out_data_length: *mut u32,
        ) -> AkStatus,
    >,
    pub release_read_sources: Option<unsafe extern "C" fn(disk_ctx: *mut c_void, lease_count: u32)>,
    pub write_target: Option<
        unsafe extern "C" fn(
            disk_ctx: *mut c_void,
            op: *const AkWriteOp,
            out_target: *mut *mut c_void,
        ) -> AkStatus,
    >,
    pub release_write_targets:
        Option<unsafe extern "C" fn(disk_ctx: *mut c_void, target_count: u32)>,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct AkResponse {
    pub Type: AkResponseType,
    pub DiskHandle: u32,
    pub ClientToken: u32,
    pub DiskRuntimeId: u64,
    pub EventId: u64,
    pub TotalSeq: u32,
    pub Flags: u32,
    pub Status: AkStatus,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct AkSessionNotice {
    pub Type: AkSessionNoticeType,
    pub Flags: u32,
    pub Status: AkStatus,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub(crate) struct AkSessionState {
    pub Lifecycle: i32,
    pub SessionId: u64,
    pub HeartbeatRunning: u8,
    pub TransportReady: u8,
    pub DiskCount: u32,
    pub AppKernelVersionBe: u32,
    pub KmdfVersionBe: u32,
    pub LastError: AkStatus,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub(crate) struct AkDiskState {
    pub Lifecycle: i32,
    pub DiskRuntimeId: u64,
    pub LastError: AkStatus,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub(crate) struct AkDiskWaitState {
    pub Stage: i32,
    pub DiskHandle: u32,
    pub ClientToken: u32,
    pub Generation: u32,
    pub StageStartTick: u64,
    pub StageElapsedMs: u64,
    pub HostCallbacksActive: u32,
    pub WorkersTotal: u32,
    pub WorkersRemaining: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub(crate) struct AkSessionStats {
    pub HeartbeatSent: u64,
    pub CommandFailures: u64,
    pub ProtocolFailures: u64,
    pub ResponsesQueued: u64,
    pub ResponsesDropped: u64,
    pub SessionNoticesQueued: u64,
    pub SessionNoticesDropped: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub(crate) struct AkComponentVersions {
    pub AppKernelVersionBe: u32,
    pub KmdfVersionBe: u32,
}

unsafe extern "C" {
    pub(crate) fn AkOpen(params: *const AkOpenParams, out_session: *mut u32) -> AkStatus;
    pub(crate) fn AkClose(session: u32);
    pub(crate) fn AkQuerySessionState(session: u32, out_state: *mut AkSessionState) -> AkStatus;
    pub(crate) fn AkQuerySessionStats(session: u32, out_stats: *mut AkSessionStats) -> AkStatus;
    pub(crate) fn AkQueryComponentVersions(out_versions: *mut AkComponentVersions) -> AkStatus;
    pub(crate) fn AkPollResponse(session: u32, out_response: *mut AkResponse) -> AkStatus;
    pub(crate) fn AkPollSessionNotice(session: u32, out_notice: *mut AkSessionNotice) -> AkStatus;
    pub(crate) fn AkCreateDisk(
        session: u32,
        params: *const AkDiskParams,
        disk_ops: *const AkDiskOps,
        disk_ctx: *mut c_void,
        out_disk: *mut u32,
    ) -> AkStatus;
    pub(crate) fn AkRemoveDisk(disk: u32) -> AkStatus;
    pub(crate) fn AkNotifyDiskDataChanged(disk: u32) -> AkStatus;
    pub(crate) fn AkQueryDiskState(disk: u32, out_state: *mut AkDiskState) -> AkStatus;
    pub(crate) fn AkQueryDiskWaitState(disk: u32, out_state: *mut AkDiskWaitState) -> AkStatus;
}

/// The narrow gateway between BackendRust and the frozen `AppKernel` ABI.
///
/// Tests replace this object with a fake; production uses [`RealBackend`] only.
pub(crate) trait AppKernelBackend: Send + Sync {
    fn open(&self, params: &AkOpenParams) -> Result<u32, AkStatus>;
    fn close(&self, session: u32);
    fn create_disk(
        &self,
        session: u32,
        params: &AkDiskParams,
        ops: &AkDiskOps,
        disk_ctx: *mut c_void,
    ) -> Result<u32, AkStatus>;
    fn remove_disk(&self, disk: u32) -> AkStatus;
    fn notify_disk_data_changed(&self, disk: u32) -> AkStatus;
    fn poll_response(&self, session: u32) -> Result<Option<AkResponse>, AkStatus>;
    fn poll_session_notice(&self, session: u32) -> Result<Option<AkSessionNotice>, AkStatus>;
    fn query_session_state(&self, session: u32) -> Result<AkSessionState, AkStatus>;
    fn query_session_stats(&self, session: u32) -> Result<AkSessionStats, AkStatus>;
    fn query_component_versions(&self) -> Result<AkComponentVersions, AkStatus>;
    fn query_disk_state(&self, disk: u32) -> Result<AkDiskState, AkStatus>;
    fn query_disk_wait_state(&self, disk: u32) -> Result<AkDiskWaitState, AkStatus>;
}

pub(crate) struct RealBackend;

impl AppKernelBackend for RealBackend {
    fn open(&self, params: &AkOpenParams) -> Result<u32, AkStatus> {
        let mut handle = 0u32;
        // SAFETY: params is a valid reference and writes a 32-bit handle into `handle`.
        let status = unsafe { AkOpen(params, &mut handle) };
        (status == AK_STATUS_SUCCESS)
            .then_some(handle)
            .ok_or(status)
    }

    fn close(&self, session: u32) {
        // SAFETY: close is synchronous and accepts any session id.
        unsafe { AkClose(session) };
    }

    fn create_disk(
        &self,
        session: u32,
        params: &AkDiskParams,
        ops: &AkDiskOps,
        disk_ctx: *mut c_void,
    ) -> Result<u32, AkStatus> {
        let mut handle = 0u32;
        // SAFETY: all pointers reference valid stack/struct data for the duration of the call.
        let status = unsafe { AkCreateDisk(session, params, ops, disk_ctx, &mut handle) };
        (status == AK_STATUS_SUCCESS)
            .then_some(handle)
            .ok_or(status)
    }

    fn remove_disk(&self, disk: u32) -> AkStatus {
        // SAFETY: disk is an opaque handle; AppKernel validates it.
        unsafe { AkRemoveDisk(disk) }
    }

    fn notify_disk_data_changed(&self, disk: u32) -> AkStatus {
        // SAFETY: disk is an opaque handle; AppKernel validates it.
        unsafe { AkNotifyDiskDataChanged(disk) }
    }

    fn poll_response(&self, session: u32) -> Result<Option<AkResponse>, AkStatus> {
        let mut response = AkResponse {
            Type: AkResponseType::DiskOnline,
            DiskHandle: 0,
            ClientToken: 0,
            DiskRuntimeId: 0,
            EventId: 0,
            TotalSeq: 0,
            Flags: 0,
            Status: 0,
        };
        // SAFETY: response is initialized and exclusively borrowed for the call.
        let status = unsafe { AkPollResponse(session, &mut response) };
        match status {
            AK_STATUS_SUCCESS => Ok(Some(response)),
            AK_STATUS_NO_MORE_ENTRIES => Ok(None),
            other => Err(other),
        }
    }

    fn poll_session_notice(&self, session: u32) -> Result<Option<AkSessionNotice>, AkStatus> {
        let mut notice = AkSessionNotice {
            Type: AkSessionNoticeType::Broken,
            Flags: 0,
            Status: 0,
        };
        // SAFETY: notice is initialized and exclusively borrowed for the call.
        let status = unsafe { AkPollSessionNotice(session, &mut notice) };
        match status {
            AK_STATUS_SUCCESS => Ok(Some(notice)),
            AK_STATUS_NO_MORE_ENTRIES => Ok(None),
            other => Err(other),
        }
    }

    fn query_session_state(&self, session: u32) -> Result<AkSessionState, AkStatus> {
        let mut state = AkSessionState::default();
        // SAFETY: state is initialized and exclusively borrowed for the call.
        let status = unsafe { AkQuerySessionState(session, &mut state) };
        (status == AK_STATUS_SUCCESS).then_some(state).ok_or(status)
    }

    fn query_session_stats(&self, session: u32) -> Result<AkSessionStats, AkStatus> {
        let mut stats = AkSessionStats::default();
        // SAFETY: stats is initialized and exclusively borrowed for the call.
        let status = unsafe { AkQuerySessionStats(session, &mut stats) };
        (status == AK_STATUS_SUCCESS).then_some(stats).ok_or(status)
    }

    fn query_component_versions(&self) -> Result<AkComponentVersions, AkStatus> {
        let mut versions = AkComponentVersions::default();
        // SAFETY: versions is initialized and exclusively borrowed for the call.
        let status = unsafe { AkQueryComponentVersions(&mut versions) };
        (status == AK_STATUS_SUCCESS)
            .then_some(versions)
            .ok_or(status)
    }

    fn query_disk_state(&self, disk: u32) -> Result<AkDiskState, AkStatus> {
        let mut state = AkDiskState::default();
        // SAFETY: state is initialized and exclusively borrowed for the call.
        let status = unsafe { AkQueryDiskState(disk, &mut state) };
        (status == AK_STATUS_SUCCESS).then_some(state).ok_or(status)
    }

    fn query_disk_wait_state(&self, disk: u32) -> Result<AkDiskWaitState, AkStatus> {
        let mut state = AkDiskWaitState::default();
        // SAFETY: state is initialized and exclusively borrowed for the call.
        let status = unsafe { AkQueryDiskWaitState(disk, &mut state) };
        (status == AK_STATUS_SUCCESS).then_some(state).ok_or(status)
    }
}
