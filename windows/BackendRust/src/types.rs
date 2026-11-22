use crate::appkernel;

pub const SECTOR_ALIGNMENT_BYTES: u32 = 512;
pub const DEFAULT_SECTOR_SIZE: u32 = SECTOR_ALIGNMENT_BYTES;
pub const DEFAULT_QUEUE_DEPTH: u32 = 96;
pub const DEFAULT_WRITE_SLOT_BYTES: u32 = 1024 * 1024;
pub const DEFAULT_READ_SPLIT_BYTES: u32 = 0;
/* 读 worker 数决定低并发时有多少个线程能同时挂批。最后一轮完整 CDM 曲线（4K）：
4 worker -> Q1 6.55 / Q32 95.16 MiB/s，8 worker -> Q1 9.41 / Q32 65.21。
取 4：这台设备的读并发上限只有 ~16，Q32 是主战场，Q1 的差距远小于 Q32 的
损失。每批槽数由 AppKernel 的起步值 + AIMD 自己定，不再靠 worker 数凑满批。 */
pub const DEFAULT_READ_WORKER_COUNT: u16 = 4;
/* 写批的每一轮往返有约 250 us 的固定成本，吞吐 ≈ 并发批数 × 槽数 / 往返。
实测 4 个 worker（Q32 下 4 × 8 槽）明显优于 8 个（4 × 8 为 61.9k，
8 × 4 为 51.8k）：批数一多，staging 锁、ack 线程和驱动完成路径的争用
会把每批往返从 520 us 拉到 650 us，涨出来的并发被抵消。 */
pub const DEFAULT_WRITE_WORKER_COUNT: u16 = 4;
pub const DEFAULT_FRIENDLY_NAME: &str = "Zightch YumeDisk";
pub const DEFAULT_ACK_BATCH_MAX_RANGES: u32 = DEFAULT_QUEUE_DEPTH;
pub const EVENT_WAIT_POLL_MS: u32 = 100;
pub const DEFAULT_HEARTBEAT_INTERVAL_MS: u32 = 1000;
pub const DEFAULT_INITIAL_RESPONSE_QUEUE_CAPACITY: u32 = 1024;
pub const DEFAULT_INITIAL_SESSION_NOTICE_QUEUE_CAPACITY: u32 = 1024;
pub const MAX_BUFFERED_LOG_LINES: usize = 256;

pub const YUMEDISK_MIN_TARGET_ID: u32 = appkernel::YUMEDISK_MIN_TARGET_ID;
pub const YUMEDISK_MAX_USABLE_TARGET_ID: u32 = appkernel::YUMEDISK_MAX_USABLE_TARGET_ID;
pub const YUMEDISK_MAX_TARGETS: u32 = appkernel::YUMEDISK_MAX_TARGETS;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ManagedDiskResponseType {
    DiskOnline,
    DiskRemoved,
    WriteFinalCommitted,
    WriteFinalRejected,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ManagedDiskResponse {
    pub response_type: ManagedDiskResponseType,
    pub target_id: u32,
    pub disk_runtime_id: u64,
    pub event_id: u64,
    pub total_seq: u32,
    pub flags: u32,
    pub status: i32,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ManagedSessionNoticeType {
    Broken,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ManagedSessionNotice {
    pub notice_type: ManagedSessionNoticeType,
    pub flags: u32,
    pub status: i32,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ManagedDiskEventType {
    Reserved0,
    TargetRemoved,
    /// 系统弹出已把在途写排空：应用接管 staging 后必须回 ack。
    StopPending,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ManagedDiskEvent {
    pub event_type: ManagedDiskEventType,
    pub target_id: u32,
    pub disk_runtime_id: u64,
    pub flags: u32,
    /// StopPending 的接管 attempt 号，来自驱动事件 Flags；回 ack 时原样传回。
    pub attempt: u32,
    pub status: i32,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionConfig {
    pub heartbeat_interval_ms: u32,
    pub initial_response_queue_capacity: u32,
    pub initial_session_notice_queue_capacity: u32,
}

impl Default for SessionConfig {
    fn default() -> Self {
        Self {
            heartbeat_interval_ms: DEFAULT_HEARTBEAT_INTERVAL_MS,
            initial_response_queue_capacity: DEFAULT_INITIAL_RESPONSE_QUEUE_CAPACITY,
            initial_session_notice_queue_capacity: DEFAULT_INITIAL_SESSION_NOTICE_QUEUE_CAPACITY,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DiskConfig {
    pub target_id: u32,
    pub sector_size: u32,
    pub disk_size_bytes: u64,
    pub queue_depth: u32,
    pub write_slot_bytes: u32,
    pub read_split_bytes: u32,
    pub read_worker_count: u16,
    pub write_worker_count: u16,
    pub ack_batch_max_ranges: u32,
    pub read_only: bool,
    pub friendly_name: String,
}

impl Default for DiskConfig {
    fn default() -> Self {
        Self {
            target_id: YUMEDISK_MAX_TARGETS,
            sector_size: DEFAULT_SECTOR_SIZE,
            disk_size_bytes: 0,
            queue_depth: DEFAULT_QUEUE_DEPTH,
            write_slot_bytes: DEFAULT_WRITE_SLOT_BYTES,
            read_split_bytes: DEFAULT_READ_SPLIT_BYTES,
            read_worker_count: DEFAULT_READ_WORKER_COUNT,
            write_worker_count: DEFAULT_WRITE_WORKER_COUNT,
            ack_batch_max_ranges: DEFAULT_ACK_BATCH_MAX_RANGES,
            read_only: false,
            friendly_name: DEFAULT_FRIENDLY_NAME.to_string(),
        }
    }
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct ManagedDiskSnapshot {
    pub target_id: u32,
    pub disk_size_bytes: u64,
    pub sector_size: u32,
    pub read_only: bool,
    /// The media's own cache still holds data for this disk.
    pub cache_busy: bool,
    /// Write fragments staged in the backend that the commit thread has not
    /// copied into the media yet. Ejecting with a non-zero count drops them.
    pub pending_write_fragments: u32,
    pub read_copy_ns: u64,
    pub read_copy_count: u64,
    pub read_completion_ns: u64,
    pub read_completion_count: u64,
    pub read_submit_ns: u64,
    pub read_submit_count: u64,
    pub read_batch_slot_count: u32,
    pub write_submit_ns: u64,
    pub write_submit_count: u64,
    pub write_completion_ns: u64,
    pub write_completion_count: u64,
    pub read_pending_max: u32,
    pub read_batch_slot_max: u32,
    pub commit_acquire_ns: u64,
    pub commit_write_ns: u64,
    pub commit_finish_ns: u64,
    pub commit_count: u64,
    pub lifecycle_text: String,
    pub online: bool,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct BackendStatsSnapshot {
    pub heartbeat_sent: u64,
    pub command_failures: u64,
    pub protocol_failures: u64,
    pub responses_queued: u64,
    pub responses_dropped: u64,
    pub session_notices_queued: u64,
    pub session_notices_dropped: u64,
    pub disk_count: u64,
}

/// A bounded, non-blocking view of the backend state for incident diagnostics.
///
/// This type deliberately contains only counters, state codes and availability
/// bits.  It must not grow to include disk identifiers, paths, payloads or
/// other user-controlled data.  Callers should treat a `false` availability
/// bit as an explicit lock-contention/closed-state result, not as zero.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct BackendDiagnosticSnapshot {
    pub captured_micros: u64,
    pub session_available: bool,
    pub session_open: bool,
    pub session_state: u8,
    pub session_id: u64,
    pub heartbeat_running: bool,
    pub transport_ready: bool,
    pub session_last_error: AkStatusCode,
    pub open_state_available: bool,
    pub open_succeeded: bool,
    pub open_status: AkStatusCode,
    pub open_win32_error: u32,
    pub stop_requested: bool,
    pub response_queue_available: bool,
    pub response_queue_depth: u32,
    pub event_queue_available: bool,
    pub event_queue_depth: u32,
    pub session_notice_queue_available: bool,
    pub session_notice_queue_depth: u32,
    pub disk_map_available: bool,
    pub disk_map_count: u32,
    pub disk_runtime_available_count: u32,
    pub disk_runtime_unavailable_count: u32,
    pub disk_running_count: u32,
    pub appkernel_stats_available: bool,
    pub heartbeat_sent: u64,
    pub command_failures: u64,
    pub protocol_failures: u64,
    pub responses_queued: u64,
    pub responses_dropped: u64,
    pub session_notices_queued: u64,
    pub session_notices_dropped: u64,
}

/// Keep native status values opaque to BackendRust consumers while retaining
/// their original bit pattern in a signed 32-bit field.
pub type AkStatusCode = i32;

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct DebugSnapshot {
    pub session_state_text: String,
    pub stats: BackendStatsSnapshot,
    pub disks: Vec<ManagedDiskSnapshot>,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct ComponentVersionSnapshot {
    pub appkernel_version_text: String,
    pub kmdf_version_text: String,
    pub scsi_version_text: String,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct DiskMetadata {
    pub target_id: u32,
    pub sector_size: u32,
    pub disk_size_bytes: u64,
    pub read_only: bool,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct DiskQueueConfig {
    pub queue_depth: u32,
    pub write_slot_bytes: u32,
    pub read_split_bytes: u32,
    pub read_worker_count: u16,
    pub write_worker_count: u16,
    pub ack_batch_max_ranges: u32,
}
