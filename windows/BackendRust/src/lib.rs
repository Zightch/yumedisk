//! BackendRust: safe Rust host surface for the frozen `AppKernel` 0.1.2.3 ABI.

mod appkernel;
mod callbacks;
mod config;
mod device;
mod diagnostics;
mod disk;
mod error;
mod events;
mod session;
mod types;

#[cfg(test)]
mod tests;

pub use device::{DiskAccess, DiskCallbacks, Section};
pub use diagnostics::BackendDiagnosticHandle;
pub use diagnostics::query_component_version_snapshot;
pub use error::{
    BackendError, CreateDiskError, CreateDiskErrorKind, NotifyError, RemoveError, SessionError,
};
pub use session::Session;
pub use types::{
    BackendDiagnosticSnapshot, CloseReport, ComponentVersionSnapshot, DEFAULT_ACK_BATCH_MAX_RANGES,
    DEFAULT_FRIENDLY_NAME, DEFAULT_INITIAL_RESPONSE_QUEUE_CAPACITY,
    DEFAULT_INITIAL_SESSION_NOTICE_QUEUE_CAPACITY, DEFAULT_QUEUE_DEPTH, DEFAULT_READ_WORKER_COUNT,
    DEFAULT_SECTOR_SIZE, DEFAULT_WRITE_SLOT_BYTES, DEFAULT_WRITE_WORKER_COUNT, Disk, DiskParams,
    DiskSnapshot, DiskWaitSnapshot, Event, FRIENDLY_NAME_MAX_CODE_UNITS, MAX_ACK_BATCH_MAX_RANGES,
    MAX_LOG_LINES, MAX_SLOT_BUFFERS, RemovePolicy, SECTOR_ALIGNMENT_BYTES, STAGING_BACKLOG_MAX,
    STAGING_BACKLOG_MIN, STAGING_BACKLOG_QUEUE_FACTOR, SessionConfig, SessionSnapshot,
    SessionStats,
};
