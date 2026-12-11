use std::collections::{BTreeMap, VecDeque};
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicUsize};
use std::sync::mpsc;
use std::sync::{Arc, Condvar, Mutex, RwLock};
use std::thread::JoinHandle;

use crate::appkernel;
use crate::media::Media;
use crate::staging::StagingStore;
use crate::types;

use super::{STAGING_BACKLOG_MAX, STAGING_BACKLOG_MIN, STAGING_BACKLOG_PER_QUEUE_DEPTH};

pub(super) struct StagingBacklog {
    pub(super) pending: Mutex<usize>,
    pub(super) changed: Condvar,
    pub(super) limit: usize,
}

#[derive(Default)]
pub(super) struct DiskLifecycleState {
    pub(super) handle: usize,
    /// 已插入盘表、但 `AkCreateDisk` 还没返回。快照显示 `creating`，删除
    /// 拒绝这个窗口；创建由 `create_gate` 与会话关闭串行。
    pub(super) creating: bool,
    /// 单盘拆除的所有权标记。置位后新的 `stage_write` / `write_target`
    /// 一律拒绝；只有把 handle 取出来的调用者可以推进拆除。
    pub(super) removing: bool,
    /// `AkRemoveDisk` 已成功、handle 已清零。拆除方还要在锁外接管 staging、
    /// 析构 media 并摘表；这期间另一个拆除调用者看到 `removed` 必须按
    /// “已经拆掉”返回 `Ok(None)`，不能把 handle==0 误判成建盘窗口。
    pub(super) removed: bool,
}

/// 关闭推进的单一所有者状态机。`Idle` 时没有关闭者；`Closing` 表示有一个
/// 调用者正在推进，后来的调用者必须等它结束；`Closed` 表示关闭已完成，
/// 后来的调用者直接返回。`open()` 会把它重置回 `Idle`。
#[derive(Clone, Copy, PartialEq, Eq, Default)]
pub(super) enum ClosePhase {
    #[default]
    Idle,
    Closing,
    Closed,
}

#[derive(Default)]
pub(super) struct CloseGate {
    pub(super) phase: Mutex<ClosePhase>,
    pub(super) finished: Condvar,
}

pub(super) struct DiskMediaState {
    /// Shared so a read can clone the handle under the runtime lock and call
    /// into the media after the lock is released (network reads may block in
    /// `read_locked` while reconnecting).
    pub(super) instance: Option<Arc<dyn Media>>,
}

pub(super) struct DiskRuntime {
    pub(super) inner: Arc<Inner>,
    pub(super) metadata: types::DiskMetadata,
    pub(super) queue_config: types::DiskQueueConfig,
    pub(super) lifecycle: DiskLifecycleState,
    pub(super) media: DiskMediaState,
    /// Whether this media can hand a writable address to the miniport through
    /// `target_ptr`. Reads that copy through `read_locked` must then hold a
    /// `media_readers` lease for the copy, otherwise the miniport could write
    /// the same bytes through the raw pointer while the host copies them.
    /// Network media and read-only files never expose a target, so their reads
    /// stay out of the direct-write handshake (and out of commit's wait).
    pub(super) direct_write_capable: bool,
    pub(super) staging: StagingStore,
    /// Reads that handed a media pointer to the miniport and have not released
    /// it yet. A commit waits for this to drop to zero before it writes, so the
    /// bytes behind a handed-out pointer cannot change under the copy.
    pub(super) media_readers: AtomicUsize,
    /// Write fragments whose media address was handed to the miniport and whose
    /// payload it will copy when it settles the ack. While this is non-zero a
    /// read source lease could alias a copy the driver is about to make, so
    /// `read_source` declines and the read goes through the copy path. The
    /// count comes back through `release_write_targets` once the post carrying
    /// those acks has completed.
    pub(super) direct_writes: AtomicUsize,
    /// True while a commit has the media instance out of `media` and is copying
    /// into it, so the runtime lock is not held during that copy. Readers wait
    /// on this instead of on the runtime write lock.
    pub(super) media_copy_active: AtomicBool,
    /// Write-slot buffers the miniport is not holding. Slots come in a few
    /// sizes (small slots save the per-post mapping cost on small writes), so
    /// the pool keeps each buffer's own length and matches on it.
    pub(super) slot_buffers: Mutex<Vec<Vec<u8>>>,
    /// Staged fragments that still own a slot buffer. `stage_write` waits on
    /// this once it reaches the limit, which is what keeps a slow commit from
    /// accumulating an unbounded amount of resident memory.
    pub(super) backlog: Arc<StagingBacklog>,
}

impl DiskRuntime {
    pub(super) fn new(inner: Arc<Inner>, disk_config: &types::DiskConfig) -> Self {
        let backlog_limit = ((disk_config.queue_depth as usize) * STAGING_BACKLOG_PER_QUEUE_DEPTH)
            .clamp(STAGING_BACKLOG_MIN, STAGING_BACKLOG_MAX);

        Self {
            inner,
            metadata: types::DiskMetadata {
                target_id: disk_config.target_id,
                sector_size: disk_config.sector_size,
                disk_size_bytes: disk_config.disk_size_bytes,
                read_only: disk_config.read_only,
            },
            queue_config: types::DiskQueueConfig {
                queue_depth: disk_config.queue_depth,
                write_slot_bytes: disk_config.write_slot_bytes,
                read_split_bytes: disk_config.read_split_bytes,
                read_worker_count: disk_config.read_worker_count,
                write_worker_count: disk_config.write_worker_count,
                ack_batch_max_ranges: disk_config.ack_batch_max_ranges,
            },
            lifecycle: DiskLifecycleState::default(),
            media: DiskMediaState { instance: None },
            direct_write_capable: false,
            staging: StagingStore::new(),
            media_readers: AtomicUsize::new(0),
            direct_writes: AtomicUsize::new(0),
            media_copy_active: AtomicBool::new(false),
            slot_buffers: Mutex::new(Vec::new()),
            backlog: Arc::new(StagingBacklog {
                pending: Mutex::new(0),
                changed: Condvar::new(),
                limit: backlog_limit,
            }),
        }
    }
}

/// 一次待提交的写：staging 记录已经在盘 runtime 里，提交线程只差把它拷进媒体。
pub(super) struct CommitJob {
    pub(super) runtime: Arc<RwLock<DiskRuntime>>,
    pub(super) target_id: u32,
    pub(super) event_id: u64,
}

pub(super) struct Inner {
    pub(super) session_config: Mutex<types::SessionConfig>,
    /// `AkOpen` 返回的 opaque 会话句柄（id 编码，不是可解引用指针）；0 表示未打开。
    pub(super) session: Mutex<usize>,
    pub(super) stop_event: Mutex<usize>,
    pub(super) stop: AtomicBool,
    /// Set before `close()` tears anything down. While it is true the disk
    /// callbacks refuse new stage and direct-write work, so a write acked
    /// after the commit thread has been joined cannot be lost silently.
    pub(super) closing: AtomicBool,
    /// Serializes `close()`: only the owner advances teardown, later callers
    /// wait for it to finish instead of racing the commit thread.
    pub(super) close_gate: CloseGate,
    /// Serializes disk creation against controlled close. A create holds this
    /// from the target/insert decision through `AkCreateDisk`, so close cannot
    /// snapshot the disk map while a runtime is inserted without a handle.
    pub(super) create_gate: Mutex<()>,
    /// 自动选 target 的游标：从上次分配的下一个开始找，避免刚被系统移除的
    /// target 立刻复用（迟到的 unit 移除只按 target 号作用）。
    pub(super) target_cursor: AtomicU32,
    pub(super) disk_runtimes: Mutex<BTreeMap<u32, Arc<RwLock<DiskRuntime>>>>,
    pub(super) disk_responses: Mutex<VecDeque<types::ManagedDiskResponse>>,
    pub(super) disk_events: Mutex<VecDeque<types::ManagedDiskEvent>>,
    pub(super) session_notices: Mutex<VecDeque<types::ManagedSessionNotice>>,
    pub(super) log_lines: Mutex<Vec<String>>,
    pub(super) signal_thread: Mutex<Option<JoinHandle<()>>>,
    pub(super) commit_sender: Mutex<Option<mpsc::Sender<CommitJob>>>,
    pub(super) commit_thread: Mutex<Option<JoinHandle<()>>>,
    pub(super) open_status: Mutex<appkernel::AkStatus>,
    pub(super) open_win32_error: Mutex<u32>,
    pub(super) open_succeeded: Mutex<bool>,
}
