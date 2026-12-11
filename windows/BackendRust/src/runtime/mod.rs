use std::collections::{BTreeMap, VecDeque};
use std::sync::atomic::{AtomicBool, AtomicU32};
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
pub use disks::AdoptOutcome;
pub use disks::RemoveError;
pub use disks::StopSettleOutcome;
pub use disks::STOP_ACK_TIMEOUT;
pub use disks::STOP_ADOPT_TIMEOUT;
pub use disks::settle_stop_pending_with;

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
        /* 进程退出路径不调用受控 close：显式关闭命令才走 `close()`。
           这里只停提交链并按 Discard 放弃未提交数据。 */
        self.shutdown_for_process_exit();
        /* 有意的进程级泄漏：提交线程或仍被 AppKernel 引用的媒体可能还在
           使用 Inner，不能在 Drop 里析构。进程终止时由系统回收。 */
        std::mem::forget(Arc::clone(&self.inner));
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
                closing: AtomicBool::new(false),
                close_gate: Default::default(),
                create_gate: Mutex::new(()),
                target_cursor: AtomicU32::new(0),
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
mod tests;
