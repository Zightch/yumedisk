use std::collections::{BTreeMap, VecDeque};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use crate::appkernel;
use crate::types;
use crate::win32;

mod callbacks;
mod diagnostics;
mod disks;
mod dispatch;
mod format;
mod lifecycle;
mod model;
mod staging;

pub use diagnostics::BackendDiagnosticHandle;

use model::Inner;

/// How many staged fragments the write path may hold before a write waits for
/// a commit. Every fragment owns one whole write-slot buffer, so this is also
/// the bound on staging memory: without it a commit that falls behind turns
/// the backlog into gigabytes and the process starts thrashing instead of
/// catching up.
const STAGING_BACKLOG_PER_QUEUE_DEPTH: usize = 4;
const STAGING_BACKLOG_MIN: usize = 64;
const STAGING_BACKLOG_MAX: usize = 256;
/// Stop waiting even if nothing commits: a commit that keeps failing leaves
/// the backlog pinned, and a worker stuck in the callback could otherwise
/// never observe the disk stop event.
const STAGING_BACKLOG_WAIT: Duration = Duration::from_secs(3);
/// Slot buffers kept for reuse. A burst legitimately needs more while its
/// writes are staged, but once they are committed the extra buffers would
/// otherwise stay resident for the life of the process.
const SLOT_BUFFER_POOL_MAX: usize = 64;

/// How long a commit waits for handed-out media leases before it gives up and
/// rejects the write. Leases live only for the duration of one submitted
/// command, so anything close to this means the endpoint stopped settling.
const MEDIA_LEASE_WAIT: Duration = Duration::from_secs(2);

/// Wall-clock milliseconds since the Unix epoch, used for activity stamps that
/// a host compares against its own clock.
pub(super) fn unix_time_ms() -> u64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|value| value.as_millis() as u64)
        .unwrap_or(0)
}

/* 临时测量：写路径各段的微秒累加，用来找 4K 写吞吐的串行点。 */
static PROBE_STAGE_CALLS: AtomicU64 = AtomicU64::new(0);
static PROBE_STAGE_US: AtomicU64 = AtomicU64::new(0);
static PROBE_STAGE_WAIT_US: AtomicU64 = AtomicU64::new(0);
static PROBE_STAGE_LOCK_US: AtomicU64 = AtomicU64::new(0);
static PROBE_STAGE_POOL_MISS: AtomicU64 = AtomicU64::new(0);
static PROBE_COMMIT_ENQ_CALLS: AtomicU64 = AtomicU64::new(0);
static PROBE_COMMIT_ENQ_US: AtomicU64 = AtomicU64::new(0);

fn probe_add(counter: &AtomicU64, value: u64) {
    counter.fetch_add(value, Ordering::Relaxed);
}

fn probe_us(elapsed: Duration) -> u64 {
    elapsed.as_micros() as u64
}

pub struct BackendContext {
    inner: Arc<Inner>,
}

impl Default for BackendContext {
    fn default() -> Self {
        Self::new()
    }
}

impl Drop for BackendContext {
    fn drop(&mut self) {
        self.close();
    }
}

impl BackendContext {
    pub fn new() -> Self {
        Self {
            inner: Arc::new(Inner {
                session_config: Mutex::new(types::SessionConfig::default()),
                session: Mutex::new(0),
                stop_event: Mutex::new(0),
                stop: AtomicBool::new(false),
                disk_runtimes: Mutex::new(BTreeMap::new()),
                disk_responses: Mutex::new(VecDeque::new()),
                disk_events: Mutex::new(VecDeque::new()),
                session_notices: Mutex::new(VecDeque::new()),
                log_lines: Mutex::new(Vec::new()),
                signal_thread: Mutex::new(None),
                commit_sender: Mutex::new(None),
                commit_thread: Mutex::new(None),
                open_status: Mutex::new(appkernel::AK_STATUS_SUCCESS),
                open_win32_error: Mutex::new(win32::ERROR_SUCCESS),
                open_succeeded: Mutex::new(false),
            }),
        }
    }

    pub fn diagnostic_handle(&self) -> BackendDiagnosticHandle {
        BackendDiagnosticHandle {
            inner: Arc::downgrade(&self.inner),
        }
    }
}

#[cfg(test)]
#[path = "runtime_test.rs"]
mod tests;
