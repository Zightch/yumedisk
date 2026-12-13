use crate::appkernel;

pub const SECTOR_ALIGNMENT_BYTES: u32 = 512;
pub const DEFAULT_SECTOR_SIZE: u32 = SECTOR_ALIGNMENT_BYTES;
pub const DEFAULT_QUEUE_DEPTH: u32 = 96;
pub const DEFAULT_WRITE_SLOT_BYTES: u32 = 1024 * 1024;
pub const DEFAULT_READ_SPLIT_BYTES: u32 = 0;
/* 当前生产盘走 `INQUIRY.RemovableMedia=TRUE`，classpnp 会对它串行化 I/O：
   同一时刻只有一笔读 SRB，多个读 worker 并不能提高驱动侧并发，反而让每个
   worker 各挂一副几乎总是 1 格的批，平白多出提交/唤醒和锁争用。
   2026-11-23 在 9 GiB 冷文件盘上复核：4K Q32 读 4 worker 3.8k–5.1k IOPS，
   1 worker 6.5k–7.2k；640 MiB 常驻文件盘 8.1k -> 15.4k；直接页交付的
   dense 盘 1 worker 仍有约 60.2k（4 worker 60.6k，持平）。1M Q8 读两者
   同量级（0.6–0.8 GB/s），没有回退。写 worker 仍保持 4：写的提交/完成
   路径与读不同，4 个写 worker 的批化收益已在既有实验里确认。
   如果以后切到 `RemovableMedia=FALSE`，要同步把读 worker 数调回多值。 */
pub const DEFAULT_READ_WORKER_COUNT: u16 = 1;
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
    /// StopRequest 的接管 attempt 号，来自驱动事件 Flags；回 StopResponse 时原样传回。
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
    /// copied into the media yet. Safe removal hands them to the media; an
    /// application eject, invalidation or confirmed exit discards them.
    pub pending_write_fragments: u32,
    pub lifecycle_text: String,
    pub online: bool,
}

/// Non-blocking view of one disk's current invariant-wait stage. Diagnostic
/// only; never used to drive recovery.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct ManagedDiskWaitSnapshot {
    pub target_id: u32,
    pub stage: u32,
    pub generation: u32,
    pub elapsed_ms: u64,
    pub host_callbacks_active: u32,
    pub workers_total: u32,
    pub workers_remaining: u32,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct BackendStatsSnapshot {    pub heartbeat_sent: u64,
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
    /* 驱动版本以 KMDF 为准；SCSI 子驱动版本只在建盘启动时校验，不在这里展示。 */
    pub driver_version_text: String,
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
