//! Public data types and constants for the BackendRust SDK.

use std::sync::Arc;

pub const SECTOR_ALIGNMENT_BYTES: u32 = 512;
pub const DEFAULT_SECTOR_SIZE: u32 = 512;
pub const DEFAULT_QUEUE_DEPTH: u32 = 96;
pub const DEFAULT_WRITE_SLOT_BYTES: u32 = 1024 * 1024;
pub const DEFAULT_READ_WORKER_COUNT: u16 = 1;
pub const DEFAULT_WRITE_WORKER_COUNT: u16 = 4;
pub const DEFAULT_ACK_BATCH_MAX_RANGES: u32 = 96;
pub const DEFAULT_FRIENDLY_NAME: &str = "Zightch YumeDisk";
pub const DEFAULT_INITIAL_RESPONSE_QUEUE_CAPACITY: u32 = 1024;
pub const DEFAULT_INITIAL_SESSION_NOTICE_QUEUE_CAPACITY: u32 = 1024;
pub const MAX_ACK_BATCH_MAX_RANGES: u32 = 128;
pub const FRIENDLY_NAME_MAX_CODE_UNITS: usize = 127;
pub const MAX_LOG_LINES: usize = 256;
pub const MAX_SLOT_BUFFERS: usize = 64;
pub const STAGING_BACKLOG_MIN: usize = 64;
pub const STAGING_BACKLOG_MAX: usize = 256;
pub const STAGING_BACKLOG_QUEUE_FACTOR: usize = 4;

/// Configuration for opening one `Session`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionConfig {
    pub initial_response_queue_capacity: u32,
    pub initial_session_notice_queue_capacity: u32,
}

impl Default for SessionConfig {
    fn default() -> Self {
        Self {
            initial_response_queue_capacity: DEFAULT_INITIAL_RESPONSE_QUEUE_CAPACITY,
            initial_session_notice_queue_capacity: DEFAULT_INITIAL_SESSION_NOTICE_QUEUE_CAPACITY,
        }
    }
}

/// Parameters used to create one disk. Its capacity comes from the supplied `Media`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DiskParams {
    pub device_id: Option<u32>,
    pub sector_size: u32,
    pub queue_depth: u32,
    pub write_slot_bytes: u32,
    pub read_worker_count: u16,
    pub write_worker_count: u16,
    pub ack_batch_max_ranges: u32,
    pub read_only: bool,
    pub friendly_name: String,
}

impl Default for DiskParams {
    fn default() -> Self {
        Self {
            device_id: None,
            sector_size: DEFAULT_SECTOR_SIZE,
            queue_depth: DEFAULT_QUEUE_DEPTH,
            write_slot_bytes: DEFAULT_WRITE_SLOT_BYTES,
            read_worker_count: DEFAULT_READ_WORKER_COUNT,
            write_worker_count: DEFAULT_WRITE_WORKER_COUNT,
            ack_batch_max_ranges: DEFAULT_ACK_BATCH_MAX_RANGES,
            read_only: false,
            friendly_name: DEFAULT_FRIENDLY_NAME.to_string(),
        }
    }
}

/// Which teardown action to apply to still-uncommitted staged writes.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RemovePolicy {
    Adopt,
    Discard,
}

/// Snapshot of one disk.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DiskSnapshot {
    pub device_id: u32,
    pub disk_handle: u32,
    pub disk_size_bytes: u64,
    pub sector_size: u32,
    pub read_only: bool,
    pub cache_busy: bool,
    pub pending_write_fragments: u32,
    pub lifecycle_text: String,
    pub online: bool,
}

/// Counters returned by `AkQuerySessionStats` plus the number of disks in this session.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct SessionStats {
    pub heartbeat_sent: u64,
    pub command_failures: u64,
    pub protocol_failures: u64,
    pub responses_queued: u64,
    pub responses_dropped: u64,
    pub session_notices_queued: u64,
    pub session_notices_dropped: u64,
    pub disk_count: usize,
}

/// Complete session diagnostic snapshot.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionSnapshot {
    pub session_state_text: String,
    pub stats: SessionStats,
    pub disks: Vec<DiskSnapshot>,
}

/// Result returned by `Session::close`.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct CloseReport {
    pub disks_released: usize,
}

/// Event delivered to the single session event consumer.
#[derive(Debug, Clone)]
pub enum Event {
    SessionBroken {
        status: i32,
    },
    StopRequest {
        disk: Disk,
        attempt: u32,
    },
    StopResult {
        disk: Disk,
        attempt: u32,
        status: i32,
    },
    DeviceRemoved {
        disk: Disk,
    },
}

/// Formatted `AppKernel` / driver version snapshot plus the driver max disk count.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct ComponentVersionSnapshot {
    pub appkernel_version_text: String,
    pub driver_version_text: String,
    pub max_disk_count: u32,
}

/// One disk's `AK_DISK_WAIT_STATE` probe.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct DiskWaitSnapshot {
    pub stage: i32,
    pub disk_handle: u32,
    pub client_token: u32,
    pub generation: u32,
    pub stage_start_tick: u64,
    pub stage_elapsed_ms: u64,
    pub host_callbacks_active: u32,
    pub workers_total: u32,
    pub workers_remaining: u32,
}

/// Nonblocking diagnostic snapshot of a session.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct BackendDiagnosticSnapshot {
    pub captured_micros: u64,
    pub session_available: bool,
    pub session_open: bool,
    pub session_state_text: String,
    pub session_id: u64,
    pub heartbeat_running: bool,
    pub transport_ready: bool,
    pub session_last_error: i32,
    pub closing: bool,
    pub broken: bool,
    pub stop_requested: bool,
    pub event_queue_available: bool,
    pub event_queue_depth: usize,
    pub event_queue_capacity: usize,
    pub disk_map_available: bool,
    pub disk_count: usize,
    pub disk_running_count: usize,
    pub pending_write_fragments_total: usize,
    pub appkernel_stats_available: bool,
    pub heartbeat_sent: u64,
    pub command_failures: u64,
    pub protocol_failures: u64,
    pub responses_queued: u64,
    pub responses_dropped: u64,
    pub session_notices_queued: u64,
    pub session_notices_dropped: u64,
    pub responses_observed: u64,
}

/// The disk handle exposed to the upper layer.
///
/// Identity is this object, not `device_id`. Clones refer to the same disk.
pub struct Disk {
    pub(crate) inner: Arc<crate::disk::DiskInner>,
}

impl Clone for Disk {
    fn clone(&self) -> Self {
        Self {
            inner: Arc::clone(&self.inner),
        }
    }
}

impl std::fmt::Debug for Disk {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("Disk")
            .field("device_id", &self.inner.device_id())
            .finish()
    }
}
