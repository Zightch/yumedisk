use std::collections::BTreeMap;
use std::collections::VecDeque;
use std::ffi::c_void;
use std::mem::ManuallyDrop;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::RwLock;
use std::sync::RwLockReadGuard;
use std::sync::TryLockError;
use std::sync::Weak;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::sync::mpsc;
use std::thread;
use std::thread::JoinHandle;
use std::time::Duration;
use std::time::Instant;

use crate::appkernel;
use crate::config;
use crate::error::BackendError;
use crate::media::Media;
use crate::staging::StagingStore;
use crate::types;
use crate::win32;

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

struct StagingBacklog {
    pending: Mutex<usize>,
    changed: Condvar,
    limit: usize,
}

fn format_status_hex(status: appkernel::AkStatus) -> String {
    format!("0x{:08X}", status as u32)
}

fn format_version_be(version_be: u32) -> String {
    format!(
        "{}.{}.{}.{}",
        (version_be >> 24) & 0xff,
        (version_be >> 16) & 0xff,
        (version_be >> 8) & 0xff,
        version_be & 0xff
    )
}

fn format_version_be_if_known(version_be: u32) -> String {
    if version_be == 0 {
        return String::new();
    }

    format_version_be(version_be)
}

fn make_component_version_snapshot(
    appkernel_version_be: u32,
    kmdf_version_be: u32,
    scsi_version_be: u32,
) -> types::ComponentVersionSnapshot {
    types::ComponentVersionSnapshot {
        appkernel_version_text: format_version_be_if_known(appkernel_version_be),
        kmdf_version_text: format_version_be_if_known(kmdf_version_be),
        scsi_version_text: format_version_be_if_known(scsi_version_be),
    }
}

fn lifecycle_to_text(lifecycle: appkernel::AkLifecycleState) -> &'static str {
    match lifecycle {
        appkernel::AkLifecycleState::Init => "init",
        appkernel::AkLifecycleState::Starting => "starting",
        appkernel::AkLifecycleState::Running => "running",
        appkernel::AkLifecycleState::Removing => "removing",
        appkernel::AkLifecycleState::Closing => "closing",
        appkernel::AkLifecycleState::Closed => "closed",
        appkernel::AkLifecycleState::Broken => "broken",
    }
}

fn map_disk_response_type(
    response_type: appkernel::AkResponseType,
) -> types::ManagedDiskResponseType {
    match response_type {
        appkernel::AkResponseType::DiskOnline => types::ManagedDiskResponseType::DiskOnline,
        appkernel::AkResponseType::DiskRemoved => types::ManagedDiskResponseType::DiskRemoved,
        appkernel::AkResponseType::WriteFinalCommitted => {
            types::ManagedDiskResponseType::WriteFinalCommitted
        }
        appkernel::AkResponseType::WriteFinalRejected => {
            types::ManagedDiskResponseType::WriteFinalRejected
        }
    }
}

fn map_session_notice_type(
    notice_type: appkernel::AkSessionNoticeType,
) -> types::ManagedSessionNoticeType {
    match notice_type {
        appkernel::AkSessionNoticeType::Broken => types::ManagedSessionNoticeType::Broken,
    }
}

fn map_disk_event_type(event_type: appkernel::AkDiskEventType) -> types::ManagedDiskEventType {
    match event_type {
        appkernel::AkDiskEventType::Reserved0 => types::ManagedDiskEventType::Reserved0,
    }
}

fn wide_from_multibyte(text: *const i8, code_page: u32) -> String {
    if text.is_null() {
        return String::new();
    }

    // SAFETY: Windows API length query.
    let length =
        unsafe { win32::MultiByteToWideChar(code_page, 0, text, -1, core::ptr::null_mut(), 0) };
    if length <= 1 {
        return String::new();
    }

    let mut buffer = vec![0u16; length as usize];
    // SAFETY: allocated target buffer.
    let written =
        unsafe { win32::MultiByteToWideChar(code_page, 0, text, -1, buffer.as_mut_ptr(), length) };
    if written <= 1 {
        return String::new();
    }

    if let Some(&0) = buffer.last() {
        buffer.pop();
    }
    String::from_utf16_lossy(&buffer)
}

fn wide_from_text(text: *const i8) -> String {
    let result = wide_from_multibyte(text, win32::CP_UTF8);
    if !result.is_empty() {
        return result;
    }
    wide_from_multibyte(text, win32::CP_ACP)
}

fn read_only_to_text(read_only: bool) -> &'static str {
    if read_only { "true" } else { "false" }
}

fn make_empty_disk_state() -> appkernel::AkDiskState {
    appkernel::AkDiskState {
        lifecycle: appkernel::AkLifecycleState::Init,
        target_id: 0,
        disk_runtime_id: 0,
        read_workers_running: 0,
        write_workers_running: 0,
        ack_flusher_running: 0,
        last_error: 0,
    }
}

fn append_log_inner(inner: &Inner, text: String) {
    {
        let mut log_lines = inner.log_lines.lock().expect("log_lines poisoned");
        if log_lines.len() >= types::MAX_BUFFERED_LOG_LINES {
            log_lines.remove(0);
        }
        log_lines.push(text.clone());
    }

    let mut wide_text: Vec<u16> = text.encode_utf16().collect();
    wide_text.push('\n' as u16);
    wide_text.push(0);
    // SAFETY: null-terminated UTF-16 buffer.
    unsafe { win32::OutputDebugStringW(wide_text.as_ptr()) };
}

#[derive(Default)]
struct DiskLifecycleState {
    handle: usize,
}

struct DiskMediaState {
    instance: Option<Box<dyn Media>>,
}

struct DiskRuntime {
    inner: Arc<Inner>,
    metadata: types::DiskMetadata,
    queue_config: types::DiskQueueConfig,
    lifecycle: DiskLifecycleState,
    media: DiskMediaState,
    staging: StagingStore,
    /// Reads that handed a media pointer to the miniport and have not released
    /// it yet. A commit waits for this to drop to zero before it writes, so the
    /// bytes behind a handed-out pointer cannot change under the copy.
    media_readers: AtomicUsize,
    /// Write fragments whose media address was handed to the miniport and whose
    /// payload it will copy when it settles the ack. While this is non-zero a
    /// read source lease could alias a copy the driver is about to make, so
    /// `read_source` declines and the read goes through the copy path. The
    /// count comes back through `release_write_targets` once the post carrying
    /// those acks has completed.
    direct_writes: AtomicUsize,
    /// True while a commit has the media instance out of `media` and is copying
    /// into it, so the runtime lock is not held during that copy. Readers wait
    /// on this instead of on the runtime write lock.
    media_copy_active: AtomicBool,
    /// Write-slot buffers the miniport is not holding. Slots come in a few
    /// sizes (small slots save the per-post mapping cost on small writes), so
    /// the pool keeps each buffer's own length and matches on it.
    slot_buffers: Mutex<Vec<Vec<u8>>>,
    /// Staged fragments that still own a slot buffer. `stage_write` waits on
    /// this once it reaches the limit, which is what keeps a slow commit from
    /// accumulating an unbounded amount of resident memory.
    backlog: Arc<StagingBacklog>,
}

impl DiskRuntime {
    fn new(inner: Arc<Inner>, disk_config: &types::DiskConfig) -> Self {
        let backlog_limit = ((disk_config.queue_depth as usize)
            * STAGING_BACKLOG_PER_QUEUE_DEPTH)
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
struct CommitJob {
    runtime: Arc<RwLock<DiskRuntime>>,
    target_id: u32,
    event_id: u64,
}

struct Inner {
    session_config: Mutex<types::SessionConfig>,
    session: Mutex<usize>,
    stop_event: Mutex<usize>,
    stop: AtomicBool,
    disk_runtimes: Mutex<BTreeMap<u32, Arc<RwLock<DiskRuntime>>>>,
    disk_responses: Mutex<VecDeque<types::ManagedDiskResponse>>,
    disk_events: Mutex<VecDeque<types::ManagedDiskEvent>>,
    session_notices: Mutex<VecDeque<types::ManagedSessionNotice>>,
    log_lines: Mutex<Vec<String>>,
    signal_thread: Mutex<Option<JoinHandle<()>>>,
    commit_sender: Mutex<Option<mpsc::Sender<CommitJob>>>,
    commit_thread: Mutex<Option<JoinHandle<()>>>,
    open_status: Mutex<appkernel::AkStatus>,
    open_win32_error: Mutex<u32>,
    open_succeeded: Mutex<bool>,
}

/// A weak, non-blocking diagnostic view of a backend context.
///
/// The handle does not keep the backend, AppKernel session or disk runtimes
/// alive.  It is intended to be retained by an external diagnostic provider
/// and queried from a separate thread while normal I/O is in progress.
#[derive(Debug, Clone)]
pub struct BackendDiagnosticHandle {
    inner: Weak<Inner>,
}

impl BackendDiagnosticHandle {
    pub fn try_snapshot(&self) -> types::BackendDiagnosticSnapshot {
        let Some(inner) = self.inner.upgrade() else {
            return types::BackendDiagnosticSnapshot::default();
        };

        let mut snapshot = types::BackendDiagnosticSnapshot {
            captured_micros: diagnostic_clock_micros(),
            stop_requested: inner.stop.load(Ordering::Acquire),
            ..types::BackendDiagnosticSnapshot::default()
        };

        match inner.open_succeeded.try_lock() {
            Ok(open_succeeded) => {
                snapshot.open_state_available = true;
                snapshot.open_succeeded = *open_succeeded;
            }
            Err(TryLockError::WouldBlock) => {}
            Err(TryLockError::Poisoned(error)) => {
                snapshot.open_state_available = true;
                snapshot.open_succeeded = *error.into_inner();
            }
        }

        match inner.open_status.try_lock() {
            Ok(open_status) => snapshot.open_status = *open_status,
            Err(TryLockError::WouldBlock) => {}
            Err(TryLockError::Poisoned(error)) => {
                snapshot.open_status = *error.into_inner();
            }
        }

        match inner.open_win32_error.try_lock() {
            Ok(open_win32_error) => snapshot.open_win32_error = *open_win32_error,
            Err(TryLockError::WouldBlock) => {}
            Err(TryLockError::Poisoned(error)) => {
                snapshot.open_win32_error = *error.into_inner();
            }
        }

        match inner.session.try_lock() {
            Ok(session) => {
                snapshot.session_available = true;
                snapshot.session_open = *session != 0;
                if *session != 0 {
                    let session_ptr = *session as *mut appkernel::AkSession;
                    let mut session_state = appkernel::AkSessionState {
                        lifecycle: appkernel::AkLifecycleState::Init,
                        session_id: 0,
                        heartbeat_running: 0,
                        transport_ready: 0,
                        disk_count: 0,
                        appkernel_version_be: 0,
                        kmdf_version_be: 0,
                        scsi_version_be: 0,
                        last_error: 0,
                    };
                    // SAFETY: the session guard prevents BackendContext::close
                    // from closing this AppKernel session during this short query.
                    let status =
                        unsafe { appkernel::AkQuerySessionState(session_ptr, &mut session_state) };
                    if status == appkernel::AK_STATUS_SUCCESS {
                        snapshot.session_state = session_state.lifecycle as u8;
                        snapshot.heartbeat_running = session_state.heartbeat_running != 0;
                        snapshot.transport_ready = session_state.transport_ready != 0;
                        snapshot.session_id = session_state.session_id;
                        snapshot.session_last_error = session_state.last_error;
                    } else {
                        snapshot.session_last_error = status;
                    }

                    let mut session_stats = appkernel::AkSessionStats::default();
                    // SAFETY: the same session guard keeps the handle valid.
                    let stats_status =
                        unsafe { appkernel::AkQuerySessionStats(session_ptr, &mut session_stats) };
                    if stats_status == appkernel::AK_STATUS_SUCCESS {
                        snapshot.appkernel_stats_available = true;
                        snapshot.heartbeat_sent = session_stats.heartbeat_sent;
                        snapshot.command_failures = session_stats.command_failures;
                        snapshot.protocol_failures = session_stats.protocol_failures;
                        snapshot.responses_queued = session_stats.responses_queued;
                        snapshot.responses_dropped = session_stats.responses_dropped;
                        snapshot.session_notices_queued = session_stats.session_notices_queued;
                        snapshot.session_notices_dropped = session_stats.session_notices_dropped;
                    } else if snapshot.session_last_error == 0 {
                        snapshot.session_last_error = stats_status;
                    }
                }
            }
            Err(TryLockError::WouldBlock) => {}
            Err(TryLockError::Poisoned(error)) => {
                snapshot.session_available = true;
                snapshot.session_open = *error.into_inner() != 0;
            }
        }

        fill_backend_queues_and_disks(&inner, &mut snapshot);
        snapshot
    }
}

fn fill_backend_queues_and_disks(inner: &Inner, snapshot: &mut types::BackendDiagnosticSnapshot) {
    fill_queue_depth(
        &inner.disk_responses,
        &mut snapshot.response_queue_available,
        &mut snapshot.response_queue_depth,
    );
    fill_queue_depth(
        &inner.disk_events,
        &mut snapshot.event_queue_available,
        &mut snapshot.event_queue_depth,
    );
    fill_queue_depth(
        &inner.session_notices,
        &mut snapshot.session_notice_queue_available,
        &mut snapshot.session_notice_queue_depth,
    );

    match inner.disk_runtimes.try_lock() {
        Ok(runtimes) => fill_disk_runtime_counts(&runtimes, snapshot),
        Err(TryLockError::WouldBlock) => {}
        Err(TryLockError::Poisoned(error)) => {
            fill_disk_runtime_counts(&error.into_inner(), snapshot)
        }
    }
}

fn fill_queue_depth<T>(queue: &Mutex<VecDeque<T>>, available: &mut bool, depth: &mut u32) {
    match queue.try_lock() {
        Ok(queue) => {
            *available = true;
            *depth = u32::try_from(queue.len()).unwrap_or(u32::MAX);
        }
        Err(TryLockError::WouldBlock) => {}
        Err(TryLockError::Poisoned(error)) => {
            *available = true;
            *depth = u32::try_from(error.into_inner().len()).unwrap_or(u32::MAX);
        }
    }
}

fn fill_disk_runtime_counts(
    runtimes: &BTreeMap<u32, Arc<RwLock<DiskRuntime>>>,
    snapshot: &mut types::BackendDiagnosticSnapshot,
) {
    snapshot.disk_map_available = true;
    snapshot.disk_map_count = u32::try_from(runtimes.len()).unwrap_or(u32::MAX);
    for runtime in runtimes.values() {
        match runtime.try_read() {
            Ok(runtime) => {
                snapshot.disk_runtime_available_count =
                    snapshot.disk_runtime_available_count.saturating_add(1);
                if runtime.lifecycle.handle != 0 {
                    let mut state = make_empty_disk_state();
                    // SAFETY: the runtime read guard keeps the disk handle
                    // owned by this runtime for this short state query.
                    let status = unsafe {
                        appkernel::AkQueryDiskState(
                            runtime.lifecycle.handle as *mut appkernel::AkDisk,
                            &mut state,
                        )
                    };
                    if status == appkernel::AK_STATUS_SUCCESS
                        && matches!(state.lifecycle, appkernel::AkLifecycleState::Running)
                    {
                        snapshot.disk_running_count = snapshot.disk_running_count.saturating_add(1);
                    }
                }
            }
            Err(TryLockError::WouldBlock) => {
                snapshot.disk_runtime_unavailable_count =
                    snapshot.disk_runtime_unavailable_count.saturating_add(1);
            }
            Err(TryLockError::Poisoned(error)) => {
                let runtime = error.into_inner();
                snapshot.disk_runtime_available_count =
                    snapshot.disk_runtime_available_count.saturating_add(1);
                if runtime.lifecycle.handle != 0 {
                    let mut state = make_empty_disk_state();
                    // SAFETY: poisoned runtime still owns the handle; this is
                    // a best-effort diagnostic query.
                    let status = unsafe {
                        appkernel::AkQueryDiskState(
                            runtime.lifecycle.handle as *mut appkernel::AkDisk,
                            &mut state,
                        )
                    };
                    if status == appkernel::AK_STATUS_SUCCESS
                        && matches!(state.lifecycle, appkernel::AkLifecycleState::Running)
                    {
                        snapshot.disk_running_count = snapshot.disk_running_count.saturating_add(1);
                    }
                }
            }
        }
    }
}

fn diagnostic_clock_micros() -> u64 {
    use std::sync::OnceLock;
    use std::time::Instant;

    static ORIGIN: OnceLock<Instant> = OnceLock::new();
    u64::try_from(ORIGIN.get_or_init(Instant::now).elapsed().as_micros()).unwrap_or(u64::MAX)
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

    fn snapshot_disk_runtimes(&self) -> Vec<Arc<RwLock<DiskRuntime>>> {
        self.inner
            .disk_runtimes
            .lock()
            .expect("disk map poisoned")
            .values()
            .cloned()
            .collect()
    }

    fn find_disk_runtime(&self, target_id: u32) -> Option<Arc<RwLock<DiskRuntime>>> {
        self.inner
            .disk_runtimes
            .lock()
            .expect("disk map poisoned")
            .get(&target_id)
            .cloned()
    }

    fn insert_disk_runtime(&self, disk_runtime: Arc<RwLock<DiskRuntime>>) {
        let target_id = disk_runtime
            .read()
            .expect("disk runtime poisoned")
            .metadata
            .target_id;
        self.inner
            .disk_runtimes
            .lock()
            .expect("disk map poisoned")
            .insert(target_id, disk_runtime);
    }

    fn erase_disk_runtime(&self, target_id: u32) {
        self.inner
            .disk_runtimes
            .lock()
            .expect("disk map poisoned")
            .remove(&target_id);
    }

    fn disk_runtime_exists(&self, target_id: u32) -> bool {
        self.inner
            .disk_runtimes
            .lock()
            .expect("disk map poisoned")
            .contains_key(&target_id)
    }

    fn make_managed_disk_snapshot(
        &self,
        disk_runtime: &Arc<RwLock<DiskRuntime>>,
    ) -> types::ManagedDiskSnapshot {
        let runtime = disk_runtime.read().expect("disk runtime poisoned");
        let mut snapshot = types::ManagedDiskSnapshot {
            target_id: runtime.metadata.target_id,
            disk_size_bytes: runtime.metadata.disk_size_bytes,
            sector_size: runtime.metadata.sector_size,
            read_only: runtime.metadata.read_only,
            cache_busy: runtime
                .media
                .instance
                .as_ref()
                .is_some_and(|media| media.cache_busy()),
            lifecycle_text: String::from("unknown"),
            online: false,
        };

        if runtime.lifecycle.handle != 0 {
            let mut disk_state = make_empty_disk_state();
            // SAFETY: valid AppKernel handle while runtime exists.
            let status = unsafe {
                appkernel::AkQueryDiskState(
                    runtime.lifecycle.handle as *mut appkernel::AkDisk,
                    &mut disk_state,
                )
            };
            if status == appkernel::AK_STATUS_SUCCESS {
                snapshot.online =
                    matches!(disk_state.lifecycle, appkernel::AkLifecycleState::Running);
                snapshot.lifecycle_text = lifecycle_to_text(disk_state.lifecycle).to_string();
            }
        }

        snapshot
    }

    fn handle_appkernel_response(&self, response_record: &appkernel::AkResponse) {
        self.enqueue_disk_response(response_record);

        let Some(disk_runtime) = self.find_disk_runtime(response_record.target_id) else {
            return;
        };

        match response_record.response_type {
            appkernel::AkResponseType::DiskOnline => {}
            appkernel::AkResponseType::WriteFinalCommitted => {
                self.enqueue_commit(disk_runtime, response_record);
            }
            appkernel::AkResponseType::WriteFinalRejected => {
                reject_disk_runtime_staging(&disk_runtime, response_record.event_id);
            }
            appkernel::AkResponseType::DiskRemoved => {}
        }
    }

    /* 提交不是响应分发。一次提交要把 1 MiB 从 staging 拷进媒体，量到约 200 µs；
       放在唯一的 signal 线程上，它就把响应队列排空挡在拷贝后面（实测 util 97–99%）。
       这里只把活交给提交线程；通道不在（未开或已关）时才退回本线程同步提交，
       保证关闭路径上不会有响应丢了不提交。 */
    fn enqueue_commit(
        &self,
        runtime: Arc<RwLock<DiskRuntime>>,
        response_record: &appkernel::AkResponse,
    ) {
        let job = CommitJob {
            runtime,
            target_id: response_record.target_id,
            event_id: response_record.event_id,
        };
        let probe_start = Instant::now();
        let sender = self
            .inner
            .commit_sender
            .lock()
            .expect("commit_sender poisoned");
        let unsent = match sender.as_ref() {
            Some(channel) => match channel.send(job) {
                Ok(()) => None,
                Err(mpsc::SendError(job)) => Some(job),
            },
            None => Some(job),
        };
        drop(sender);
        probe_add(&PROBE_COMMIT_ENQ_CALLS, 1);
        probe_add(&PROBE_COMMIT_ENQ_US, probe_us(probe_start.elapsed()));

        if let Some(job) = unsent {
            if !commit_disk_runtime_staging(&job.runtime, job.event_id) {
                self.append_log(format!(
                    "[backend] commit write failed, target={}, event={}",
                    job.target_id, job.event_id
                ));
            }
        }
    }

    fn handle_appkernel_session_notice(&self, notice_record: &appkernel::AkSessionNotice) {
        self.enqueue_session_notice(notice_record);

        match notice_record.notice_type {
            appkernel::AkSessionNoticeType::Broken => {
                self.append_log(format!(
                    "[backend] session broken, status={}",
                    format_status_hex(notice_record.status)
                ));
                self.inner.stop.store(true, Ordering::Relaxed);
                let stop_event = *self.inner.stop_event.lock().expect("stop_event poisoned");
                if stop_event != 0 {
                    // SAFETY: event handle created by CreateEventW.
                    unsafe { win32::SetEvent(stop_event as win32::Handle) };
                }
            }
        }
    }

    fn enqueue_disk_response(&self, response_record: &appkernel::AkResponse) {
        let response = types::ManagedDiskResponse {
            response_type: map_disk_response_type(response_record.response_type),
            target_id: response_record.target_id,
            disk_runtime_id: response_record.disk_runtime_id,
            event_id: response_record.event_id,
            total_seq: response_record.total_seq,
            flags: response_record.flags,
            status: response_record.status,
        };
        self.inner
            .disk_responses
            .lock()
            .expect("disk_responses poisoned")
            .push_back(response);
    }

    fn enqueue_disk_event(&self, event_record: &appkernel::AkDiskEvent) {
        let event = types::ManagedDiskEvent {
            event_type: map_disk_event_type(event_record.event_type),
            target_id: event_record.target_id,
            disk_runtime_id: event_record.disk_runtime_id,
            flags: event_record.flags,
            status: event_record.status,
        };
        self.inner
            .disk_events
            .lock()
            .expect("disk_events poisoned")
            .push_back(event);
    }

    fn enqueue_session_notice(&self, notice_record: &appkernel::AkSessionNotice) {
        let notice = types::ManagedSessionNotice {
            notice_type: map_session_notice_type(notice_record.notice_type),
            flags: notice_record.flags,
            status: notice_record.status,
        };
        self.inner
            .session_notices
            .lock()
            .expect("session_notices poisoned")
            .push_back(notice);
    }

    fn signal_stop(&self, log_message: String) {
        self.append_log(log_message);
        self.inner.stop.store(true, Ordering::Relaxed);
        let stop_event = *self.inner.stop_event.lock().expect("stop_event poisoned");
        if stop_event != 0 {
            // SAFETY: event handle created by CreateEventW.
            unsafe { win32::SetEvent(stop_event as win32::Handle) };
        }
    }

    /* 常驻信令循环，每轮批量推进一次当前可见工作：
       收完响应队列 -> 收完会话通知队列 -> 两条队列都空时才阻塞等待。
       响应队列的等待事件由 `AkResponseQueuePush` 入队时 `SetEvent`，
       出队到空时 `ResetEvent`，所以空闲等待不会丢唤醒：只要在等待前已有新响应，
       事件保持置位，`AkWaitResponse` 立即返回。等待本身只作为空闲上限，
       不再是每轮固定付出的 100 ms 轮询。 */
    fn run_signal_loop(inner: Arc<Inner>) {
        let context = ManuallyDrop::new(Self { inner });
        /* 临时测量：信令线程每笔响应的轮询/分发耗时，以及写路径其它分段的累计值。 */
        let probe_start = Instant::now();
        let mut probe_responses = 0u64;
        let mut probe_poll_us = 0u64;
        let mut probe_handle_us = 0u64;
        let mut probe_print = Instant::now();

        'signal: loop {
            if context.inner.stop.load(Ordering::Relaxed) {
                break;
            }

            let session = *context.inner.session.lock().expect("session poisoned");
            if session == 0 {
                break;
            }

            let mut progressed = false;

            loop {
                let mut response_record = appkernel::AkResponse {
                    response_type: appkernel::AkResponseType::DiskOnline,
                    target_id: 0,
                    disk_runtime_id: 0,
                    event_id: 0,
                    total_seq: 0,
                    flags: 0,
                    status: 0,
                };

                // SAFETY: valid session while open.
                let probe_poll_start = Instant::now();
                let response_status = unsafe {
                    appkernel::AkPollResponse(
                        session as *mut appkernel::AkSession,
                        &mut response_record,
                    )
                };
                probe_poll_us += probe_us(probe_poll_start.elapsed());
                if response_status == appkernel::AK_STATUS_SUCCESS {
                    let probe_handle_start = Instant::now();
                    context.handle_appkernel_response(&response_record);
                    probe_handle_us += probe_us(probe_handle_start.elapsed());
                    probe_responses += 1;
                    if probe_print.elapsed() >= Duration::from_secs(2) {
                        let wall = probe_start.elapsed().as_secs_f64();
                        eprintln!(
                            "AKPROBE signal responses={} poll_avg_us={:.2} handle_avg_us={:.2} \
                             stage_calls={} stage_avg_us={:.2} stage_wait_us={} stage_lock_us={} \
                             pool_miss={} commit_enq_calls={} commit_enq_avg_us={:.2} wall_s={:.1}",
                            probe_responses,
                            probe_poll_us as f64 / probe_responses as f64,
                            probe_handle_us as f64 / probe_responses as f64,
                            PROBE_STAGE_CALLS.load(Ordering::Relaxed),
                            PROBE_STAGE_US.load(Ordering::Relaxed) as f64
                                / PROBE_STAGE_CALLS.load(Ordering::Relaxed).max(1) as f64,
                            PROBE_STAGE_WAIT_US.load(Ordering::Relaxed),
                            PROBE_STAGE_LOCK_US.load(Ordering::Relaxed),
                            PROBE_STAGE_POOL_MISS.load(Ordering::Relaxed),
                            PROBE_COMMIT_ENQ_CALLS.load(Ordering::Relaxed),
                            PROBE_COMMIT_ENQ_US.load(Ordering::Relaxed) as f64
                                / PROBE_COMMIT_ENQ_CALLS.load(Ordering::Relaxed).max(1) as f64,
                            wall
                        );
                        probe_print = Instant::now();
                    }
                    progressed = true;
                    continue;
                }
                if response_status != appkernel::AK_STATUS_NO_MORE_ENTRIES {
                    context.signal_stop(format!(
                        "[backend] response loop failed, status={}",
                        format_status_hex(response_status)
                    ));
                    break 'signal;
                }
                break;
            }

            loop {
                let mut notice_record = appkernel::AkSessionNotice {
                    notice_type: appkernel::AkSessionNoticeType::Broken,
                    flags: 0,
                    status: 0,
                };
                // SAFETY: valid session while open.
                let notice_status = unsafe {
                    appkernel::AkPollSessionNotice(
                        session as *mut appkernel::AkSession,
                        &mut notice_record,
                    )
                };
                if notice_status == appkernel::AK_STATUS_SUCCESS {
                    context.handle_appkernel_session_notice(&notice_record);
                    progressed = true;
                    continue;
                }
                if notice_status != appkernel::AK_STATUS_NO_MORE_ENTRIES {
                    context.signal_stop(format!(
                        "[backend] session notice loop failed, status={}",
                        format_status_hex(notice_status)
                    ));
                    break 'signal;
                }
                break;
            }

            if progressed || context.inner.stop.load(Ordering::Relaxed) {
                continue;
            }

            let mut response_record = appkernel::AkResponse {
                response_type: appkernel::AkResponseType::DiskOnline,
                target_id: 0,
                disk_runtime_id: 0,
                event_id: 0,
                total_seq: 0,
                flags: 0,
                status: 0,
            };
            // SAFETY: valid session while open.
            let wait_status = unsafe {
                appkernel::AkWaitResponse(
                    session as *mut appkernel::AkSession,
                    types::EVENT_WAIT_POLL_MS,
                    &mut response_record,
                )
            };
            if wait_status == appkernel::AK_STATUS_SUCCESS {
                context.handle_appkernel_response(&response_record);
                continue;
            }
            if wait_status == appkernel::AK_STATUS_TIMEOUT
                || wait_status == appkernel::AK_STATUS_NO_MORE_ENTRIES
                || wait_status == appkernel::AK_STATUS_DEVICE_NOT_READY
            {
                continue;
            }

            context.signal_stop(format!(
                "[backend] response wait failed, status={}",
                format_status_hex(wait_status)
            ));
            break;
        }
    }

    /* 唯一的提交线程：按响应到达顺序把 staging 记录拷进媒体。
       signal 线程只负责排空响应/通知队列，两边不再互相排队。
       通道关闭（close 里 drop sender）后把队列里剩下的提交做完再退出。 */
    fn run_commit_loop(inner: Weak<Inner>, receiver: mpsc::Receiver<CommitJob>) {
        /* 临时测量：提交线程的每笔耗时、忙占比与排队等待。 */
        let probe_start = Instant::now();
        let mut probe_jobs = 0u64;
        let mut probe_busy = Duration::ZERO;
        let mut probe_max = Duration::ZERO;
        let mut probe_print = Instant::now();
        while let Ok(job) = receiver.recv() {
            let probe_job_start = Instant::now();
            let probe_ok = commit_disk_runtime_staging(&job.runtime, job.event_id);
            let probe_elapsed = probe_job_start.elapsed();
            probe_jobs += 1;
            probe_busy += probe_elapsed;
            if probe_elapsed > probe_max {
                probe_max = probe_elapsed;
            }
            if probe_print.elapsed() >= Duration::from_secs(2) {
                let wall = probe_start.elapsed();
                eprintln!(
                    "AKPROBE commit jobs={} avg_us={:.1} max_us={:.1} busy_pct={:.1} wall_s={:.1}",
                    probe_jobs,
                    probe_busy.as_secs_f64() * 1_000_000.0 / probe_jobs as f64,
                    probe_max.as_secs_f64() * 1_000_000.0,
                    probe_busy.as_secs_f64() * 100.0 / wall.as_secs_f64(),
                    wall.as_secs_f64()
                );
                probe_print = Instant::now();
            }
            if probe_ok {
                continue;
            }
            if let Some(inner) = inner.upgrade() {
                append_log_inner(
                    &inner,
                    format!(
                        "[backend] commit write failed, target={}, event={}",
                        job.target_id, job.event_id
                    ),
                );
            }
        }
    }

    fn discard_all_disk_runtime_state(&self) {
        let runtime_list = self.snapshot_disk_runtimes();
        for disk_runtime in runtime_list {
            let mut runtime = disk_runtime.write().expect("disk runtime poisoned");
            runtime.lifecycle.handle = 0;
            runtime.staging.clear_locked();
            runtime.media.instance = None;
        }
        self.inner
            .disk_runtimes
            .lock()
            .expect("disk map poisoned")
            .clear();
        self.inner
            .disk_responses
            .lock()
            .expect("disk_responses poisoned")
            .clear();
        self.inner
            .disk_events
            .lock()
            .expect("disk_events poisoned")
            .clear();
        self.inner
            .session_notices
            .lock()
            .expect("session_notices poisoned")
            .clear();
    }

    pub fn set_session_config(
        &self,
        session_config: types::SessionConfig,
    ) -> Result<(), BackendError> {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session != 0 {
            self.append_log("[backend] ignore session config update while open".to_string());
            return Ok(());
        }

        *self
            .inner
            .session_config
            .lock()
            .expect("session_config poisoned") = session_config;
        Ok(())
    }

    pub fn session_config(&self) -> types::SessionConfig {
        self.inner
            .session_config
            .lock()
            .expect("session_config poisoned")
            .clone()
    }

    pub fn open(&self) -> bool {
        let mut session_guard = self.inner.session.lock().expect("session poisoned");
        if *session_guard != 0 {
            return true;
        }

        self.inner.stop.store(false, Ordering::Relaxed);
        *self.inner.open_status.lock().expect("open_status poisoned") =
            appkernel::AK_STATUS_SUCCESS;
        *self
            .inner
            .open_win32_error
            .lock()
            .expect("open_win32_error poisoned") = win32::ERROR_SUCCESS;
        *self
            .inner
            .open_succeeded
            .lock()
            .expect("open_succeeded poisoned") = false;

        let session_config = self.session_config();
        if let Err(error) = config::validate_session_config(&session_config) {
            *self.inner.open_status.lock().expect("open_status poisoned") =
                appkernel::AK_STATUS_INVALID_PARAMETER;
            *self
                .inner
                .open_win32_error
                .lock()
                .expect("open_win32_error poisoned") = win32::ERROR_INVALID_PARAMETER;
            self.append_log(format!(
                "[backend] invalid session config, reason={}",
                error.as_code()
            ));
            return false;
        }

        // SAFETY: CreateEventW with null security and name is valid.
        let stop_event = unsafe { win32::CreateEventW(core::ptr::null(), 1, 0, core::ptr::null()) };
        if stop_event.is_null() {
            *self.inner.open_status.lock().expect("open_status poisoned") =
                appkernel::AK_STATUS_UNSUCCESSFUL;
            *self
                .inner
                .open_win32_error
                .lock()
                .expect("open_win32_error poisoned") = unsafe { win32::GetLastError() };
            let win32_error = *self
                .inner
                .open_win32_error
                .lock()
                .expect("open_win32_error poisoned");
            self.append_log(format!(
                "[backend] create stop event failed, win32={}",
                win32_error
            ));
            return false;
        }
        *self.inner.stop_event.lock().expect("stop_event poisoned") = stop_event as usize;

        let open_params = config::build_ak_open_params(
            &session_config,
            Some(appkernel_log_callback),
            Arc::as_ptr(&self.inner) as *mut c_void,
        );
        let mut session = core::ptr::null_mut();
        // SAFETY: AppKernel open with valid params.
        let status = unsafe { appkernel::AkOpen(&open_params, &mut session) };
        if status != appkernel::AK_STATUS_SUCCESS {
            *self.inner.open_status.lock().expect("open_status poisoned") = status;
            *self
                .inner
                .open_win32_error
                .lock()
                .expect("open_win32_error poisoned") = unsafe { win32::GetLastError() };
            let win32_error = *self
                .inner
                .open_win32_error
                .lock()
                .expect("open_win32_error poisoned");
            self.append_log(format!(
                "[backend] open session failed, status={}, win32={}",
                format_status_hex(status),
                win32_error
            ));
            // SAFETY: cleanup event handle.
            unsafe { win32::CloseHandle(stop_event) };
            *self.inner.stop_event.lock().expect("stop_event poisoned") = 0;
            return false;
        }

        *session_guard = session as usize;
        *self
            .inner
            .open_succeeded
            .lock()
            .expect("open_succeeded poisoned") = true;

        let mut session_state = appkernel::AkSessionState {
            lifecycle: appkernel::AkLifecycleState::Init,
            session_id: 0,
            heartbeat_running: 0,
            transport_ready: 0,
            disk_count: 0,
            appkernel_version_be: 0,
            kmdf_version_be: 0,
            scsi_version_be: 0,
            last_error: 0,
        };
        // SAFETY: valid session query.
        let query_status = unsafe { appkernel::AkQuerySessionState(session, &mut session_state) };
        if query_status == appkernel::AK_STATUS_SUCCESS {
            self.append_log(format!(
                "[backend] session opened, id={}, lifecycle={}, transport={}",
                session_state.session_id,
                lifecycle_to_text(session_state.lifecycle),
                if session_state.transport_ready != 0 {
                    "ready"
                } else {
                    "not-ready"
                }
            ));
            self.append_log(format!(
                "[backend] appkernel={}, kmdf={}, scsi={}",
                format_version_be(session_state.appkernel_version_be),
                format_version_be(session_state.kmdf_version_be),
                format_version_be(session_state.scsi_version_be)
            ));
        } else {
            self.append_log("[backend] session opened".to_string());
        }
        self.append_log(format!(
            "[backend] sessionConfig heartbeatIntervalMs={}, initialResponseQueueCapacity={}, initialSessionNoticeQueueCapacity={}",
            session_config.heartbeat_interval_ms,
            session_config.initial_response_queue_capacity,
            session_config.initial_session_notice_queue_capacity
        ));

        let (commit_sender, commit_receiver) = mpsc::channel::<CommitJob>();
        let commit_inner = Arc::downgrade(&self.inner);
        let commit_thread =
            std::thread::spawn(move || Self::run_commit_loop(commit_inner, commit_receiver));
        *self
            .inner
            .commit_sender
            .lock()
            .expect("commit_sender poisoned") = Some(commit_sender);
        *self
            .inner
            .commit_thread
            .lock()
            .expect("commit_thread poisoned") = Some(commit_thread);

        let thread_inner = Arc::clone(&self.inner);
        let thread = std::thread::spawn(move || Self::run_signal_loop(thread_inner));
        *self
            .inner
            .signal_thread
            .lock()
            .expect("signal_thread poisoned") = Some(thread);
        true
    }

    pub fn close(&self) {
        let _ = self.remove_all_managed_disks_internal(true);
        self.inner.stop.store(true, Ordering::Relaxed);

        let stop_event = *self.inner.stop_event.lock().expect("stop_event poisoned");
        if stop_event != 0 {
            // SAFETY: event handle created by CreateEventW.
            unsafe { win32::SetEvent(stop_event as win32::Handle) };
        }

        if let Some(thread) = self
            .inner
            .signal_thread
            .lock()
            .expect("signal_thread poisoned")
            .take()
        {
            let _ = thread.join();
        }

        // signal 线程已退出，不会再有新的提交；关掉通道让提交线程把剩下的做完。
        self.inner
            .commit_sender
            .lock()
            .expect("commit_sender poisoned")
            .take();
        if let Some(thread) = self
            .inner
            .commit_thread
            .lock()
            .expect("commit_thread poisoned")
            .take()
        {
            let _ = thread.join();
        }

        let mut session_guard = self.inner.session.lock().expect("session poisoned");
        if *session_guard != 0 {
            self.append_log("[backend] closing session".to_string());
            // SAFETY: valid session while open.
            unsafe { appkernel::AkClose(*session_guard as *mut appkernel::AkSession) };
            *session_guard = 0;
        }

        self.discard_all_disk_runtime_state();

        let mut stop_event_guard = self.inner.stop_event.lock().expect("stop_event poisoned");
        if *stop_event_guard != 0 {
            // SAFETY: valid handle.
            unsafe { win32::CloseHandle(*stop_event_guard as win32::Handle) };
            *stop_event_guard = 0;
        }
    }

    pub fn append_log(&self, text: String) {
        append_log_inner(&self.inner, text);
    }

    fn query_open_session_state(&self) -> Result<appkernel::AkSessionState, String> {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            return Err(String::from("closed"));
        }

        let mut session_state = appkernel::AkSessionState {
            lifecycle: appkernel::AkLifecycleState::Init,
            session_id: 0,
            heartbeat_running: 0,
            transport_ready: 0,
            disk_count: 0,
            appkernel_version_be: 0,
            kmdf_version_be: 0,
            scsi_version_be: 0,
            last_error: 0,
        };
        // SAFETY: valid session query.
        let status = unsafe {
            appkernel::AkQuerySessionState(session as *mut appkernel::AkSession, &mut session_state)
        };
        if status != appkernel::AK_STATUS_SUCCESS {
            return Err(format!("query-failed({})", format_status_hex(status)));
        }

        Ok(session_state)
    }

    pub fn query_session_state_text(&self) -> String {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            if !*self
                .inner
                .open_succeeded
                .lock()
                .expect("open_succeeded poisoned")
            {
                let status = *self.inner.open_status.lock().expect("open_status poisoned");
                return format!("open-failed({})", format_status_hex(status));
            }
            return String::from("closed");
        }

        let session_state = match self.query_open_session_state() {
            Ok(session_state) => session_state,
            Err(error_text) => return error_text,
        };

        format!(
            "session={}, lifecycle={}, transport={}, disks={}",
            session_state.session_id,
            lifecycle_to_text(session_state.lifecycle),
            if session_state.transport_ready != 0 {
                "ready"
            } else {
                "not-ready"
            },
            session_state.disk_count
        )
    }

    pub fn query_component_version_snapshot(&self) -> types::ComponentVersionSnapshot {
        if let Ok(session_state) = self.query_open_session_state() {
            return make_component_version_snapshot(
                session_state.appkernel_version_be,
                session_state.kmdf_version_be,
                session_state.scsi_version_be,
            );
        }

        let mut versions = appkernel::AkComponentVersions {
            appkernel_version_be: 0,
            kmdf_version_be: 0,
            scsi_version_be: 0,
        };
        // SAFETY: output struct points to valid writable memory.
        let _ = unsafe { appkernel::AkQueryComponentVersions(&mut versions) };
        make_component_version_snapshot(
            versions.appkernel_version_be,
            versions.kmdf_version_be,
            versions.scsi_version_be,
        )
    }

    pub fn snapshot_log_lines(&self) -> Vec<String> {
        self.inner
            .log_lines
            .lock()
            .expect("log_lines poisoned")
            .clone()
    }

    pub fn poll_managed_disk_response(&self) -> Option<types::ManagedDiskResponse> {
        self.inner
            .disk_responses
            .lock()
            .expect("disk_responses poisoned")
            .pop_front()
    }

    pub fn poll_managed_disk_event(&self) -> Option<types::ManagedDiskEvent> {
        self.inner
            .disk_events
            .lock()
            .expect("disk_events poisoned")
            .pop_front()
    }

    pub fn poll_managed_session_notice(&self) -> Option<types::ManagedSessionNotice> {
        self.inner
            .session_notices
            .lock()
            .expect("session_notices poisoned")
            .pop_front()
    }

    pub fn snapshot_managed_disks(&self) -> Vec<types::ManagedDiskSnapshot> {
        self.snapshot_disk_runtimes()
            .into_iter()
            .map(|runtime| self.make_managed_disk_snapshot(&runtime))
            .collect()
    }

    pub fn query_backend_stats(
        &self,
        out_stats: &mut types::BackendStatsSnapshot,
        out_error_text: Option<&mut String>,
    ) -> bool {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("session-not-open");
            }
            return false;
        }

        let mut session_stats = appkernel::AkSessionStats::default();
        // SAFETY: valid session query.
        let status = unsafe {
            appkernel::AkQuerySessionStats(session as *mut appkernel::AkSession, &mut session_stats)
        };
        if status != appkernel::AK_STATUS_SUCCESS {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = format_status_hex(status);
            }
            return false;
        }

        out_stats.heartbeat_sent = session_stats.heartbeat_sent;
        out_stats.command_failures = session_stats.command_failures;
        out_stats.protocol_failures = session_stats.protocol_failures;
        out_stats.responses_queued = session_stats.responses_queued;
        out_stats.responses_dropped = session_stats.responses_dropped;
        out_stats.session_notices_queued = session_stats.session_notices_queued;
        out_stats.session_notices_dropped = session_stats.session_notices_dropped;
        out_stats.disk_count = self.snapshot_disk_runtimes().len() as u64;
        true
    }

    pub fn query_debug_snapshot(
        &self,
        out_snapshot: &mut types::DebugSnapshot,
        out_error_text: Option<&mut String>,
    ) -> bool {
        out_snapshot.session_state_text = self.query_session_state_text();
        out_snapshot.disks = self.snapshot_managed_disks();
        self.query_backend_stats(&mut out_snapshot.stats, out_error_text)
    }

    pub fn find_first_free_target(&self) -> u32 {
        let disk_runtimes = self.inner.disk_runtimes.lock().expect("disk map poisoned");
        for target_id in types::YUMEDISK_MIN_TARGET_ID..=types::YUMEDISK_MAX_USABLE_TARGET_ID {
            if !disk_runtimes.contains_key(&target_id) {
                return target_id;
            }
        }
        types::YUMEDISK_MAX_TARGETS
    }

    pub fn try_create_managed_disk(
        &self,
        mut disk_config: types::DiskConfig,
        media: Box<dyn Media>,
        out_error_text: Option<&mut String>,
    ) -> Result<u32, Box<dyn Media>> {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("session-not-open");
            }
            return Err(media);
        }

        if disk_config.target_id == types::YUMEDISK_MAX_TARGETS {
            disk_config.target_id = self.find_first_free_target();
            if disk_config.target_id >= types::YUMEDISK_MAX_TARGETS {
                if let Some(out_error_text) = out_error_text {
                    *out_error_text = String::from("no-free-target");
                }
                return Err(media);
            }
        }

        if let Err(error) = config::validate_create_disk_inputs(&disk_config, Some(media.as_ref()))
        {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from(error.as_code());
            }
            return Err(media);
        }

        if self.disk_runtime_exists(disk_config.target_id) {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("target-already-exists");
            }
            return Err(media);
        }

        let media_section = media.shared_memory_handle().unwrap_or(0);
        let runtime = Arc::new(RwLock::new(DiskRuntime::new(
            Arc::clone(&self.inner),
            &disk_config,
        )));
        {
            let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
            runtime_guard.media.instance = Some(media);
        }

        self.insert_disk_runtime(Arc::clone(&runtime));

        let params = config::build_ak_disk_params(&disk_config, media_section);
        let mut handle = core::ptr::null_mut();
        // SAFETY: valid session, media ops and runtime context.
        let status = unsafe {
            appkernel::AkCreateDisk(
                session as *mut appkernel::AkSession,
                &params,
                &AK_DISK_OPS,
                Arc::as_ptr(&runtime) as *mut c_void,
                &mut handle,
            )
        };
        if status != appkernel::AK_STATUS_SUCCESS {
            self.erase_disk_runtime(disk_config.target_id);
            let media = {
                let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
                runtime_guard.staging.clear_locked();
                runtime_guard
                    .media
                    .instance
                    .take()
                    .expect("runtime media should exist on create failure")
            };
            if let Some(out_error_text) = out_error_text {
                *out_error_text = format_status_hex(status);
            }
            self.append_log(format!(
                "[backend] create failed, target={}, status={}",
                disk_config.target_id,
                format_status_hex(status)
            ));
            return Err(media);
        }

        {
            let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
            runtime_guard.lifecycle.handle = handle as usize;
        }

        let runtime_guard = runtime.read().expect("disk runtime poisoned");
        self.append_log(format!(
            "[backend] created target={}, diskBytes={}, readOnly={}, queueDepth={}, writeSlotBytes={}, readSplitBytes={}, readWorkerCount={}, writeWorkerCount={}, ackBatchMaxRanges={}",
            disk_config.target_id,
            runtime_guard.metadata.disk_size_bytes,
            read_only_to_text(runtime_guard.metadata.read_only),
            runtime_guard.queue_config.queue_depth,
            runtime_guard.queue_config.write_slot_bytes,
            runtime_guard.queue_config.read_split_bytes,
            runtime_guard.queue_config.read_worker_count,
            runtime_guard.queue_config.write_worker_count,
            runtime_guard.queue_config.ack_batch_max_ranges
        ));
        drop(runtime_guard);

        Ok(disk_config.target_id)
    }

    pub fn create_managed_disk(
        &self,
        disk_config: types::DiskConfig,
        media: Box<dyn Media>,
        out_error_text: Option<&mut String>,
    ) -> bool {
        self.try_create_managed_disk(disk_config, media, out_error_text)
            .is_ok()
    }

    pub fn notify_managed_disk_data_changed(
        &self,
        target_id: u32,
        out_error_text: Option<&mut String>,
    ) -> bool {
        self.notify_managed_disk_data_changed_with(
            target_id,
            out_error_text,
            |disk, out_state| {
                // SAFETY: validated by BackendContext runtime lookup and handle checks.
                unsafe { appkernel::AkQueryDiskState(disk, out_state) }
            },
            |disk| {
                // SAFETY: validated by BackendContext runtime lookup and handle checks.
                unsafe { appkernel::AkNotifyDiskDataChanged(disk) }
            },
        )
    }

    pub fn remove_managed_disk_with_media(
        &self,
        target_id: u32,
        out_error_text: Option<&mut String>,
    ) -> Option<Box<dyn Media>> {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("session-not-open");
            }
            return None;
        }

        let Some(runtime) = self.find_disk_runtime(target_id) else {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("target-not-found");
            }
            return None;
        };

        let handle = runtime
            .read()
            .expect("disk runtime poisoned")
            .lifecycle
            .handle;
        if handle != 0 {
            // SAFETY: valid disk handle.
            let status = unsafe { appkernel::AkRemoveDisk(handle as *mut appkernel::AkDisk) };
            if status != appkernel::AK_STATUS_SUCCESS {
                if let Some(out_error_text) = out_error_text {
                    *out_error_text = format_status_hex(status);
                }
                self.append_log(format!(
                    "[backend] remove failed, target={}, status={}",
                    target_id,
                    format_status_hex(status)
                ));
                return None;
            }
        }

        wait_for_media_instance(runtime.as_ref());
        let media = {
            let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
            runtime_guard.lifecycle.handle = 0;
            runtime_guard.staging.clear_locked();
            runtime_guard.media.instance.take()
        };
        self.erase_disk_runtime(target_id);

        let Some(media) = media else {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("media-not-available");
            }
            self.append_log(format!(
                "[backend] remove failed, target={}, media-not-available",
                target_id
            ));
            return None;
        };

        self.append_log(format!("[backend] removed target={}", target_id));
        Some(media)
    }

    pub fn detach_managed_disk_with_media(
        &self,
        target_id: u32,
        out_error_text: Option<&mut String>,
    ) -> Option<Box<dyn Media>> {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("session-not-open");
            }
            return None;
        }

        let Some(runtime) = self.find_disk_runtime(target_id) else {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("target-not-found");
            }
            return None;
        };

        let handle = runtime
            .read()
            .expect("disk runtime poisoned")
            .lifecycle
            .handle;
        if handle != 0 {
            // SAFETY: valid disk handle.
            let status = unsafe { appkernel::AkDetachDisk(handle as *mut appkernel::AkDisk) };
            if status != appkernel::AK_STATUS_SUCCESS {
                if let Some(out_error_text) = out_error_text {
                    *out_error_text = format_status_hex(status);
                }
                self.append_log(format!(
                    "[backend] detach failed, target={}, status={}",
                    target_id,
                    format_status_hex(status)
                ));
                return None;
            }
        }

        wait_for_media_instance(runtime.as_ref());
        let media = {
            let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
            runtime_guard.lifecycle.handle = 0;
            runtime_guard.staging.clear_locked();
            runtime_guard.media.instance.take()
        };
        self.erase_disk_runtime(target_id);

        let Some(media) = media else {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("media-not-available");
            }
            self.append_log(format!(
                "[backend] detach failed, target={}, media-not-available",
                target_id
            ));
            return None;
        };

        self.append_log(format!("[backend] detached target={}", target_id));
        Some(media)
    }

    pub fn remove_managed_disk(&self, target_id: u32, out_error_text: Option<&mut String>) -> bool {
        self.remove_managed_disk_with_media(target_id, out_error_text)
            .is_some()
    }

    pub fn remove_all_managed_disks(&self) -> bool {
        self.remove_all_managed_disks_internal(false)
    }

    fn remove_all_managed_disks_internal(&self, closing: bool) -> bool {
        let runtime_list = self.snapshot_disk_runtimes();
        let session = *self.inner.session.lock().expect("session poisoned");
        let mut removed_target_ids = Vec::new();
        let mut ok = true;

        for runtime in runtime_list {
            let target_id = runtime
                .read()
                .expect("disk runtime poisoned")
                .metadata
                .target_id;
            let handle = runtime
                .read()
                .expect("disk runtime poisoned")
                .lifecycle
                .handle;

            if handle != 0 && session != 0 {
                // SAFETY: valid disk handle.
                let status = unsafe { appkernel::AkRemoveDisk(handle as *mut appkernel::AkDisk) };
                if status != appkernel::AK_STATUS_SUCCESS {
                    self.append_log(format!("[backend] remove all failed, target={}", target_id));
                    ok = false;
                    if !closing {
                        continue;
                    }
                } else {
                    runtime
                        .write()
                        .expect("disk runtime poisoned")
                        .lifecycle
                        .handle = 0;
                }
            }

            {
                let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
                runtime_guard.staging.clear_locked();
                runtime_guard.media.instance = None;
            }
            removed_target_ids.push(target_id);
        }

        let mut disk_runtimes = self.inner.disk_runtimes.lock().expect("disk map poisoned");
        for target_id in removed_target_ids {
            disk_runtimes.remove(&target_id);
        }

        self.append_log("[backend] removedAll=true".to_string());
        ok || closing
    }

    fn notify_managed_disk_data_changed_with<QueryDiskStateFn, NotifyDiskDataChangedFn>(
        &self,
        target_id: u32,
        out_error_text: Option<&mut String>,
        mut query_disk_state_fn: QueryDiskStateFn,
        mut notify_disk_data_changed_fn: NotifyDiskDataChangedFn,
    ) -> bool
    where
        QueryDiskStateFn:
            FnMut(*mut appkernel::AkDisk, &mut appkernel::AkDiskState) -> appkernel::AkStatus,
        NotifyDiskDataChangedFn: FnMut(*mut appkernel::AkDisk) -> appkernel::AkStatus,
    {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("session-not-open");
            }
            return false;
        }

        let Some(runtime) = self.find_disk_runtime(target_id) else {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("target-not-found");
            }
            return false;
        };

        let runtime_guard = runtime.read().expect("disk runtime poisoned");
        if runtime_guard.lifecycle.handle == 0 {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("disk-handle-not-ready");
            }
            return false;
        }
        let disk = runtime_guard.lifecycle.handle as *mut appkernel::AkDisk;

        let mut disk_state = make_empty_disk_state();
        let query_status = query_disk_state_fn(disk, &mut disk_state);
        if query_status != appkernel::AK_STATUS_SUCCESS {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = format!(
                    "query-disk-state-failed({})",
                    format_status_hex(query_status)
                );
            }
            self.append_log(format!(
                "[backend] query disk state before notify failed, target={}, status={}",
                target_id,
                format_status_hex(query_status)
            ));
            return false;
        }

        if !matches!(disk_state.lifecycle, appkernel::AkLifecycleState::Running) {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = format!(
                    "disk-not-running({})",
                    lifecycle_to_text(disk_state.lifecycle)
                );
            }
            self.append_log(format!(
                "[backend] notify data changed rejected, target={}, lifecycle={}",
                target_id,
                lifecycle_to_text(disk_state.lifecycle)
            ));
            return false;
        }

        let status = notify_disk_data_changed_fn(disk);
        if status != appkernel::AK_STATUS_SUCCESS {
            if let Some(out_error_text) = out_error_text {
                *out_error_text =
                    format!("notify-data-changed-failed({})", format_status_hex(status));
            }
            self.append_log(format!(
                "[backend] notify data changed failed, target={}, status={}",
                target_id,
                format_status_hex(status)
            ));
            return false;
        }

        self.append_log(format!(
            "[backend] notify data changed, target={}",
            target_id
        ));
        true
    }
}

unsafe extern "C" fn appkernel_log_callback(log_ctx: *mut c_void, level: i32, text: *const i8) {
    if log_ctx.is_null() {
        return;
    }
    // SAFETY: log_ctx is passed from BackendContext::open as Arc<Inner> pointee address and remains valid until close.
    let inner = unsafe { &*(log_ctx as *const Inner) };
    let wide_text = wide_from_text(text);
    append_log_inner(inner, format!("[AppKernel][{}] {}", level, wide_text));
}

unsafe extern "C" fn host_read_bytes(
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
    let runtime_guard = read_lock_when_media_is_ready(runtime);
    if request_end < request_begin || request_end > runtime_guard.metadata.disk_size_bytes {
        unsafe { *out_data_length = 0 };
        return appkernel::AK_STATUS_INVALID_PARAMETER;
    }

    let buffer =
        unsafe { std::slice::from_raw_parts_mut(out_buffer as *mut u8, op.data_length as usize) };
    let Some(media) = runtime_guard.media.instance.as_ref() else {
        unsafe { *out_data_length = 0 };
        return appkernel::AK_STATUS_UNSUCCESSFUL;
    };

    if media.read_locked(request_begin, buffer).is_err() {
        unsafe { *out_data_length = 0 };
        return appkernel::AK_STATUS_UNSUCCESSFUL;
    }

    runtime_guard
        .staging
        .overlay_read_locked(request_begin, buffer);
    unsafe { *out_data_length = op.data_length };
    appkernel::AK_STATUS_SUCCESS
}

/// Waits until staging has room for one more fragment. The wait is the write
/// path's backpressure: the miniport stops re-posting slots while commits are
/// behind instead of letting staged payloads pile up in memory.
fn wait_for_staging_space(runtime: &RwLock<DiskRuntime>) {
    let backlog = {
        let guard = runtime.read().expect("disk runtime poisoned");
        Arc::clone(&guard.backlog)
    };
    let mut pending = backlog.pending.lock().expect("staging backlog poisoned");
    let deadline = Instant::now() + STAGING_BACKLOG_WAIT;
    while *pending >= backlog.limit {
        let now = Instant::now();
        if now >= deadline {
            break;
        }
        let (guard, _) = backlog
            .changed
            .wait_timeout(pending, deadline - now)
            .expect("staging backlog poisoned");
        pending = guard;
    }
}

/// Takes a pooled buffer of exactly `capacity` bytes, or allocates one. Slots
/// come in more than one size, so the pool is searched instead of popped: a
/// LIFO pop would drop a buffer of the wrong size on every mismatch.
fn take_slot_buffer(pool: &mut Vec<Vec<u8>>, capacity: usize) -> Vec<u8> {
    take_slot_buffer_counted(pool, capacity).0
}

fn take_slot_buffer_counted(pool: &mut Vec<Vec<u8>>, capacity: usize) -> (Vec<u8>, bool) {
    match pool.iter().position(|buffer| buffer.len() == capacity) {
        Some(index) => (pool.swap_remove(index), false),
        None => (vec![0u8; capacity], true),
    }
}

/// Hands one write-slot buffer to AppKernel. The host keeps ownership: the
/// buffer the miniport fills comes back through `stage_write` and becomes the
/// staging record itself, so its payload is never copied on the way to media.
unsafe extern "C" fn host_acquire_write_slot_buffer(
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

unsafe extern "C" fn host_release_write_slot_buffer(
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

unsafe extern "C" fn host_stage_write(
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
    let probe_start = Instant::now();
    let runtime = unsafe { &*(disk_ctx as *const RwLock<DiskRuntime>) };
    let op = unsafe { &*op };
    let payload_offset = if data_buffer.is_null() {
        0
    } else {
        (data_buffer as usize).wrapping_sub(slot_buffer as usize)
    };

    wait_for_staging_space(runtime);
    probe_add(&PROBE_STAGE_WAIT_US, probe_us(probe_start.elapsed()));

    let probe_lock_start = Instant::now();
    let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
    probe_add(&PROBE_STAGE_LOCK_US, probe_us(probe_lock_start.elapsed()));
    let capacity = slot_capacity as usize;

    /* The slot needs a buffer for its next post before the store takes this
       one; take it from the pool first so the exclusive lock covers only the
       store update. */
    let (replacement, replacement_missed) = {
        let mut pool = runtime_guard
            .slot_buffers
            .lock()
            .expect("slot buffers poisoned");
        take_slot_buffer_counted(&mut pool, capacity)
    };
    if replacement_missed {
        probe_add(&PROBE_STAGE_POOL_MISS, 1);
    }

    // SAFETY: slot_buffer came from host_acquire_write_slot_buffer, which leaked
    // a Vec<u8> of exactly `capacity` bytes.
    let slot = unsafe { Vec::from_raw_parts(slot_buffer as *mut u8, capacity, capacity) };
    let payload_length = data_length as usize;

    let disk_size_bytes = runtime_guard.metadata.disk_size_bytes;
    let probe_status = match runtime_guard.staging.stage_write_locked(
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
    };
    drop(runtime_guard);
    probe_add(&PROBE_STAGE_CALLS, 1);
    probe_add(&PROBE_STAGE_US, probe_us(probe_start.elapsed()));
    probe_status
}

unsafe extern "C" fn host_on_disk_event(
    disk_ctx: *mut c_void,
    event_record: *const appkernel::AkDiskEvent,
) {
    if disk_ctx.is_null() || event_record.is_null() {
        return;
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
    context.enqueue_disk_event(event_record);
    append_log_inner(
        &inner,
        format!(
            "[backend] disk event type=reserved0, target={}, status={}",
            event_record.target_id,
            format_status_hex(event_record.status)
        ),
    );
}

/// Points a read's ack straight at media memory so the miniport copies from
/// there instead of from the batch output buffer. Every success takes one lease
/// that `host_release_read_sources` returns once the command carrying the ack
/// has been submitted; a commit waits for the count to drain before it writes.
unsafe extern "C" fn host_read_source(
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

    runtime_guard.media_readers.fetch_add(1, Ordering::AcqRel);
    /* A direct write may copy into media when its ack is settled. The two sides
       cannot both win: whoever took the counter second sees the other one and
       backs out, so a handed-out source pointer never aliases that copy. */
    if runtime_guard.direct_writes.load(Ordering::Acquire) != 0 {
        let _ = runtime_guard.media_readers.fetch_update(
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

unsafe extern "C" fn host_release_read_sources(disk_ctx: *mut c_void, lease_count: u32) {
    if disk_ctx.is_null() || lease_count == 0 {
        return;
    }

    // SAFETY: pointers validated above and owned by AppKernel callback contract.
    let runtime = unsafe { &*(disk_ctx as *const RwLock<DiskRuntime>) };
    let runtime_guard = runtime.read().expect("disk runtime poisoned");
    let _ = runtime_guard.media_readers.fetch_update(
        Ordering::AcqRel,
        Ordering::Acquire,
        |count| Some(count.saturating_sub(lease_count as usize)),
    );
}

/// Write-side mirror of `host_read_source`: hands the miniport the media
/// address for one write fragment so it copies the payload straight into media
/// while settling the ack. Every success holds the range against new read
/// leases; `host_release_write_targets` drops the hold once the post carrying
/// those acks has completed.
unsafe extern "C" fn host_write_target(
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

    runtime_guard.direct_writes.fetch_add(1, Ordering::AcqRel);
    /* Same gate as `host_read_source`, from the other side: whoever took its
       counter second sees the other one and backs out, so a handed-out source
       pointer never aliases this copy. */
    if runtime_guard.media_readers.load(Ordering::Acquire) != 0 {
        let _ = runtime_guard.direct_writes.fetch_update(
            Ordering::AcqRel,
            Ordering::Acquire,
            |count| Some(count.saturating_sub(1)),
        );
        return appkernel::AK_STATUS_NOT_SUPPORTED;
    }

    unsafe { *out_target = target as *mut c_void };
    appkernel::AK_STATUS_SUCCESS
}

unsafe extern "C" fn host_release_write_targets(disk_ctx: *mut c_void, target_count: u32) {
    if disk_ctx.is_null() || target_count == 0 {
        return;
    }

    // SAFETY: pointers validated above and owned by AppKernel callback contract.
    let runtime = unsafe { &*(disk_ctx as *const RwLock<DiskRuntime>) };
    let runtime_guard = runtime.read().expect("disk runtime poisoned");
    let _ = runtime_guard.direct_writes.fetch_update(
        Ordering::AcqRel,
        Ordering::Acquire,
        |count| Some(count.saturating_sub(target_count as usize)),
    );
}

const AK_DISK_OPS: appkernel::AkDiskOps = appkernel::AkDiskOps {
    read_bytes: Some(host_read_bytes),
    acquire_write_slot_buffer: Some(host_acquire_write_slot_buffer),
    release_write_slot_buffer: Some(host_release_write_slot_buffer),
    stage_write: Some(host_stage_write),
    on_event: Some(host_on_disk_event),
    read_source: Some(host_read_source),
    release_read_sources: Some(host_release_read_sources),
    write_target: Some(host_write_target),
    release_write_targets: Some(host_release_write_targets),
};

/// Takes the disk runtime read lock once no commit is copying into the media.
/// A commit takes the media instance out of the runtime and copies into it with
/// the lock released (see `commit_disk_runtime_staging`), so a read that ran in
/// that window would either find no media at all or tear the copy in progress.
fn read_lock_when_media_is_ready(runtime: &RwLock<DiskRuntime>) -> RwLockReadGuard<'_, DiskRuntime> {
    let mut spins = 0u32;
    loop {
        let guard = runtime.read().expect("disk runtime poisoned");
        if !guard.media_copy_active.load(Ordering::Acquire) {
            return guard;
        }
        drop(guard);
        /* Yield first so a short copy costs a reader no timer tick; back off to
           sleeping after a while so a spinning read pool cannot starve the
           commit's write-lock acquisition that ends the window. */
        if spins < 64 {
            spins += 1;
            thread::yield_now();
        } else {
            thread::sleep(Duration::from_micros(50));
        }
    }
}

/// How long a commit waits for handed-out media leases before it gives up and
/// rejects the write. Leases live only for the duration of one submitted
/// command, so anything close to this means the endpoint stopped settling.
const MEDIA_LEASE_WAIT: Duration = Duration::from_secs(2);

/// Waits out a commit that currently has the media instance out of the runtime.
/// Removal and detach need the instance itself, and `None` in the copy window
/// is only temporary.
fn wait_for_media_instance(runtime: &RwLock<DiskRuntime>) {
    let deadline = Instant::now() + MEDIA_LEASE_WAIT;
    while runtime
        .read()
        .expect("disk runtime poisoned")
        .media_copy_active
        .load(Ordering::Acquire)
    {
        if Instant::now() >= deadline {
            return;
        }
        thread::sleep(Duration::from_micros(50));
    }
}

fn commit_disk_runtime_staging(runtime: &Arc<RwLock<DiskRuntime>>, event_id: u64) -> bool {
    /* 借出去的媒体地址在提交者线程上被驱动直接拷贝，那段拷贝不在读锁内。
       所以提交要么等租约归零，要么放弃这次提交（拒绝写比让读看到撕裂的数据好）。
       这里用 try_write 而不是 write：还租约的一方也要拿读锁，若本线程占着写锁
       等它，就成了死锁。拿到写锁时计数仍为 0 才说明此刻没有在途的媒体指针——
       新租约只能在读锁下产生，而写锁把读锁挡在外面。

       租约归零之后，媒体实例跟着记录一起被取出来，1 MiB 到媒体的拷贝放到锁外：
       拷贝期间 `media_copy_active` 让新的读在锁外等，写槽的暂存、读的其它记账
       都不再和这段拷贝抢同一把锁。 */
    let deadline = Instant::now() + MEDIA_LEASE_WAIT;
    /* 先空转一小段：提交线程是唯一的，staging 线程又一直在拿读锁，50 µs 的
       睡眠轮询会把每笔提交拖到 ~140 µs，吞吐就卡在 ~7k/s。写锁只被短时间
       持有，空转几个调度片就能拿到；长时间拿不到再退回睡眠省 CPU。 */
    let spin_deadline = Instant::now() + Duration::from_micros(200);
    let (media, record, disk_size_bytes) = loop {
        match runtime.try_write() {
            Ok(mut guard) => {
                if guard.media_readers.load(Ordering::Acquire) == 0 {
                    let Some(media) = guard.media.instance.take() else {
                        return false;
                    };
                    guard.media_copy_active.store(true, Ordering::Release);
                    let record = guard.staging.take_record_locked(event_id);
                    let disk_size_bytes = guard.metadata.disk_size_bytes;
                    break (media, record, disk_size_bytes);
                }
            }
            Err(TryLockError::WouldBlock) => {}
            Err(TryLockError::Poisoned(_)) => panic!("disk runtime poisoned"),
        }

        let now = Instant::now();
        if now >= deadline {
            return false;
        }
        if now < spin_deadline {
            core::hint::spin_loop();
            thread::yield_now();
        } else {
            thread::sleep(Duration::from_micros(50));
        }
    };
    let mut commit_ok = true;
    if let Some(record) = record.as_ref() {
        for fragment in record.fragments.values() {
            let payload = fragment.payload();
            let end_offset = fragment
                .disk_offset_bytes
                .saturating_add(payload.len() as u64);
            if end_offset < fragment.disk_offset_bytes || end_offset > disk_size_bytes {
                commit_ok = false;
                break;
            }

            if !payload.is_empty()
                && media
                    .write_locked(fragment.disk_offset_bytes, payload)
                    .is_err()
            {
                commit_ok = false;
                break;
            }
        }
    }

    {
        let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
        runtime_guard.media.instance = Some(media);
        runtime_guard
            .media_copy_active
            .store(false, Ordering::Release);
        match (commit_ok, record) {
            (true, Some(record)) => recycle_slot_buffers_locked(&mut runtime_guard, record),
            (false, Some(record)) => {
                runtime_guard.staging.put_record_locked(event_id, record);
            }
            _ => {}
        }
    }
    commit_ok
}

/// The slot buffers are the staging records, so a write only releases its 1 MiB
/// allocation once the media copy is done with it. Handing them back to the pool
/// keeps the next write from allocating a fresh one; the pool is capped so a
/// burst's peak does not stay resident after it drains.
fn recycle_slot_buffers_locked(
    runtime_guard: &mut DiskRuntime,
    record: crate::staging::StagedWriteRecord,
) {
    let recycled = record.fragments.len();
    {
        let mut pool = runtime_guard
            .slot_buffers
            .lock()
            .expect("slot buffers poisoned");
        for fragment in record.fragments.into_values() {
            if pool.len() < SLOT_BUFFER_POOL_MAX {
                pool.push(fragment.buffer);
            }
        }
    }

    if recycled > 0 {
        let backlog = Arc::clone(&runtime_guard.backlog);
        let mut pending = backlog.pending.lock().expect("staging backlog poisoned");
        *pending = pending.saturating_sub(recycled);
        drop(pending);
        /* One freed fragment admits one stage_write; waking every waiter would
           send the others straight back to sleep. */
        for _ in 0..recycled {
            backlog.changed.notify_one();
        }
    }
}

fn reject_disk_runtime_staging(runtime: &Arc<RwLock<DiskRuntime>>, event_id: u64) {
    let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
    if let Some(record) = runtime_guard.staging.take_record_locked(event_id) {
        recycle_slot_buffers_locked(&mut runtime_guard, record);
    }
}

#[cfg(test)]
mod tests {
    use std::sync::Arc;
    use std::sync::Mutex;
    use std::sync::RwLock;

    use super::BackendContext;
    use super::DiskRuntime;
    use crate::appkernel;
    use crate::error::BackendError;
    use crate::media::Media;
    use crate::types::DiskConfig;
    use crate::types::ManagedDiskEventType;
    use crate::types::ManagedDiskResponseType;

    struct DummyMedia {
        size_bytes: u64,
        cache_busy: bool,
    }

    impl Media for DummyMedia {
        fn size_bytes(&self) -> u64 {
            self.size_bytes
        }

        fn read_locked(&self, _offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
            buffer.fill(0);
            Ok(())
        }

        fn write_locked(&self, _offset: u64, _data: &[u8]) -> Result<(), BackendError> {
            Ok(())
        }

        fn cache_busy(&self) -> bool {
            self.cache_busy
        }
    }

    struct FakeOpenSessionGuard<'a> {
        context: &'a BackendContext,
    }

    impl Drop for FakeOpenSessionGuard<'_> {
        fn drop(&mut self) {
            *self.inner_session_guard() = 0;
        }
    }

    impl FakeOpenSessionGuard<'_> {
        fn inner_session_guard(&self) -> std::sync::MutexGuard<'_, usize> {
            self.context.inner.session.lock().expect("session poisoned")
        }
    }

    fn open_fake_session(context: &BackendContext) -> FakeOpenSessionGuard<'_> {
        *context.inner.session.lock().expect("session poisoned") = 1;
        FakeOpenSessionGuard { context }
    }

    fn insert_test_runtime(
        context: &BackendContext,
        target_id: u32,
        handle: usize,
    ) -> Arc<RwLock<DiskRuntime>> {
        let disk_config = DiskConfig {
            target_id,
            disk_size_bytes: 4096,
            ..DiskConfig::default()
        };
        let runtime = Arc::new(RwLock::new(DiskRuntime::new(
            Arc::clone(&context.inner),
            &disk_config,
        )));
        runtime
            .write()
            .expect("disk runtime poisoned")
            .lifecycle
            .handle = handle;
        context.insert_disk_runtime(Arc::clone(&runtime));
        runtime
    }

    #[test]
    fn find_first_free_target_defaults_to_zero() {
        let context = BackendContext::new();
        assert_eq!(context.find_first_free_target(), 0);
    }

    #[test]
    fn session_config_roundtrip() {
        let context = BackendContext::new();
        let config = context.session_config();
        assert_eq!(config.heartbeat_interval_ms, 1000);
        assert_eq!(config.initial_response_queue_capacity, 1024);
        assert_eq!(config.initial_session_notice_queue_capacity, 1024);
    }

    #[test]
    fn diagnostic_snapshot_is_bounded_for_a_closed_backend() {
        let context = BackendContext::new();
        let snapshot = context.diagnostic_handle().try_snapshot();

        assert!(snapshot.session_available);
        assert!(!snapshot.session_open);
        assert!(snapshot.open_state_available);
        assert!(!snapshot.stop_requested);
        assert!(snapshot.response_queue_available);
        assert!(snapshot.event_queue_available);
        assert!(snapshot.session_notice_queue_available);
        assert!(snapshot.disk_map_available);
        assert_eq!(snapshot.disk_map_count, 0);
        assert!(!snapshot.appkernel_stats_available);
    }

    #[test]
    fn diagnostic_snapshot_marks_contended_state_unavailable() {
        let context = BackendContext::new();
        let runtime = insert_test_runtime(&context, 4, 0);
        let _response_guard = context
            .inner
            .disk_responses
            .lock()
            .expect("disk_responses poisoned");
        let _runtime_guard = runtime.write().expect("disk runtime poisoned");

        let snapshot = context.diagnostic_handle().try_snapshot();

        assert!(!snapshot.response_queue_available);
        assert!(snapshot.event_queue_available);
        assert!(snapshot.disk_map_available);
        assert_eq!(snapshot.disk_map_count, 1);
        assert_eq!(snapshot.disk_runtime_available_count, 0);
        assert_eq!(snapshot.disk_runtime_unavailable_count, 1);
    }

    #[test]
    fn diagnostic_handle_does_not_keep_backend_alive() {
        let handle = {
            let context = BackendContext::new();
            context.diagnostic_handle()
        };

        assert_eq!(handle.try_snapshot(), Default::default());
    }

    #[test]
    fn create_disk_requires_open_session() {
        let context = BackendContext::new();
        let disk_config = DiskConfig {
            disk_size_bytes: 4096,
            ..DiskConfig::default()
        };
        let mut error = String::new();
        let ok = context.create_managed_disk(
            disk_config,
            Box::new(DummyMedia {
                size_bytes: 4096,
                cache_busy: false,
            }),
            Some(&mut error),
        );
        assert!(!ok);
        assert_eq!(error, "session-not-open");
    }

    #[test]
    fn snapshot_managed_disks_reports_media_cache_busy() {
        let context = BackendContext::new();
        let runtime = insert_test_runtime(&context, 7, 0);
        runtime
            .write()
            .expect("disk runtime poisoned")
            .media
            .instance = Some(Box::new(DummyMedia {
            size_bytes: 4096,
            cache_busy: true,
        }));

        let snapshots = context.snapshot_managed_disks();
        assert_eq!(snapshots.len(), 1);
        assert!(snapshots[0].cache_busy);
    }

    #[test]
    fn notify_data_changed_requires_open_session() {
        let context = BackendContext::new();
        let mut error = String::new();
        let ok = context.notify_managed_disk_data_changed(0, Some(&mut error));
        assert!(!ok);
        assert_eq!(error, "session-not-open");
    }

    #[test]
    fn notify_data_changed_rejects_unknown_target() {
        let context = BackendContext::new();
        let _guard = open_fake_session(&context);
        let mut error = String::new();
        let ok = context.notify_managed_disk_data_changed(3, Some(&mut error));
        assert!(!ok);
        assert_eq!(error, "target-not-found");
    }

    #[test]
    fn notify_data_changed_rejects_runtime_without_handle() {
        let context = BackendContext::new();
        let _guard = open_fake_session(&context);
        insert_test_runtime(&context, 7, 0);
        let mut error = String::new();
        let ok = context.notify_managed_disk_data_changed(7, Some(&mut error));
        assert!(!ok);
        assert_eq!(error, "disk-handle-not-ready");
    }

    #[test]
    fn notify_data_changed_rejects_non_running_disk() {
        let context = BackendContext::new();
        let _guard = open_fake_session(&context);
        insert_test_runtime(&context, 11, 0x1000);

        let mut error = String::new();
        let ok = context.notify_managed_disk_data_changed_with(
            11,
            Some(&mut error),
            |_disk, out_state| {
                out_state.lifecycle = appkernel::AkLifecycleState::Removing;
                appkernel::AK_STATUS_SUCCESS
            },
            |_disk| panic!("notify should not run for non-running disk"),
        );
        assert!(!ok);
        assert_eq!(error, "disk-not-running(removing)");
    }

    #[test]
    fn notify_data_changed_success_stays_single_disk_and_calls_notify_once() {
        let context = BackendContext::new();
        let _guard = open_fake_session(&context);
        insert_test_runtime(&context, 19, 0x2000);

        let queried = Mutex::new(Vec::new());
        let notified = Mutex::new(Vec::new());
        let mut error = String::new();
        let ok = context.notify_managed_disk_data_changed_with(
            19,
            Some(&mut error),
            |disk, out_state| {
                queried
                    .lock()
                    .expect("queried poisoned")
                    .push(disk as usize);
                out_state.lifecycle = appkernel::AkLifecycleState::Running;
                appkernel::AK_STATUS_SUCCESS
            },
            |disk| {
                notified
                    .lock()
                    .expect("notified poisoned")
                    .push(disk as usize);
                appkernel::AK_STATUS_SUCCESS
            },
        );
        assert!(ok);
        assert!(error.is_empty());
        assert_eq!(
            queried.lock().expect("queried poisoned").as_slice(),
            &[0x2000]
        );
        assert_eq!(
            notified.lock().expect("notified poisoned").as_slice(),
            &[0x2000]
        );
    }

    #[test]
    fn notify_data_changed_failure_keeps_existing_staging_state() {
        let context = BackendContext::new();
        let _guard = open_fake_session(&context);
        let runtime = insert_test_runtime(&context, 23, 0x3000);

        {
            let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
            let disk_size_bytes = runtime_guard.metadata.disk_size_bytes;
            let op = appkernel::AkWriteOp {
                target_id: 23,
                disk_runtime_id: 0,
                event_id: 99,
                seq: 0,
                total_seq: 1,
                lba: 0,
                offset_bytes: 0,
                byte_offset_in_write: 0,
                data_length: 4,
                flags: 0,
            };
            let status = runtime_guard
                .staging
                .stage_write_locked(&op, vec![1, 2, 3, 4], 0, 4, disk_size_bytes);
            assert!(status.is_ok());
        }

        let mut error = String::new();
        let ok = context.notify_managed_disk_data_changed_with(
            23,
            Some(&mut error),
            |_disk, out_state| {
                out_state.lifecycle = appkernel::AkLifecycleState::Running;
                appkernel::AK_STATUS_SUCCESS
            },
            |_disk| appkernel::AK_STATUS_UNSUCCESSFUL,
        );
        assert!(!ok);
        assert_eq!(error, "notify-data-changed-failed(0xC0000001)");

        let mut overlay = [0u8; 4];
        runtime
            .read()
            .expect("disk runtime poisoned")
            .staging
            .overlay_read_locked(0, &mut overlay);
        assert_eq!(overlay, [1, 2, 3, 4]);
    }

    #[test]
    fn poll_managed_disk_response_returns_fifo_order() {
        let context = BackendContext::new();
        context.enqueue_disk_response(&appkernel::AkResponse {
            response_type: appkernel::AkResponseType::WriteFinalCommitted,
            target_id: 3,
            disk_runtime_id: 44,
            event_id: 55,
            total_seq: 2,
            flags: 1,
            status: appkernel::AK_STATUS_SUCCESS,
        });
        context.enqueue_disk_response(&appkernel::AkResponse {
            response_type: appkernel::AkResponseType::WriteFinalRejected,
            target_id: 4,
            disk_runtime_id: 45,
            event_id: 56,
            total_seq: 3,
            flags: 2,
            status: appkernel::AK_STATUS_UNSUCCESSFUL,
        });

        let first = context
            .poll_managed_disk_response()
            .expect("first response should exist");
        assert_eq!(
            first.response_type,
            ManagedDiskResponseType::WriteFinalCommitted
        );
        assert_eq!(first.target_id, 3);
        assert_eq!(first.event_id, 55);

        let second = context
            .poll_managed_disk_response()
            .expect("second response should exist");
        assert_eq!(
            second.response_type,
            ManagedDiskResponseType::WriteFinalRejected
        );
        assert_eq!(second.target_id, 4);
        assert_eq!(second.event_id, 56);

        assert!(context.poll_managed_disk_response().is_none());
    }

    #[test]
    fn poll_managed_disk_event_returns_fifo_order() {
        let context = BackendContext::new();
        context.enqueue_disk_event(&appkernel::AkDiskEvent {
            event_type: appkernel::AkDiskEventType::Reserved0,
            target_id: 9,
            disk_runtime_id: 101,
            flags: 1,
            status: appkernel::AK_STATUS_SUCCESS,
        });

        let event = context
            .poll_managed_disk_event()
            .expect("event should exist");
        assert_eq!(event.event_type, ManagedDiskEventType::Reserved0);
        assert_eq!(event.target_id, 9);
        assert_eq!(event.disk_runtime_id, 101);
        assert_eq!(event.flags, 1);
        assert_eq!(event.status, appkernel::AK_STATUS_SUCCESS);
        assert!(context.poll_managed_disk_event().is_none());
    }
}
