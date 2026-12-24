use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::OnceLock;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::time::Duration;
use std::time::Instant;

use crate::backend::AppResult;
use crate::backend::SessionSlot;

use super::report::print_fatal_backend;
use super::report::print_status;

pub(crate) const APP_KERNEL_DEVICE_BUSY: u32 = 0x8000_0011;
pub(crate) const NT_STATUS_ALREADY_EXISTS: u32 = 0xC000_0035;
pub(crate) const NT_STATUS_DELETE_PENDING: u32 = 0xC000_0056;
pub(crate) const STOP_JOIN_TIMEOUT: Duration = Duration::from_secs(5);
pub(crate) const WATCHDOG_INTERVAL: Duration = Duration::from_millis(500);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum TestKind {
    ConcurrencyAddRemove,
    CreateRace,
    RemoveRace,
    Normal200,
    DevidReuse200,
    SessionClose200,
    CloseRemoveRace,
    SystemEject200,
    Hold,
}

impl TestKind {
    pub(crate) fn command_name(self) -> &'static str {
        match self {
            Self::ConcurrencyAddRemove => "concurrency-add-remove",
            Self::CreateRace => "create-race",
            Self::RemoveRace => "remove-race",
            Self::Normal200 => "normal-200",
            Self::DevidReuse200 => "devid-reuse-200",
            Self::SessionClose200 => "session-close-200",
            Self::CloseRemoveRace => "close-remove-race",
            Self::SystemEject200 => "system-eject-200",
            Self::Hold => "hold",
        }
    }

    pub(crate) fn from_command(name: &str) -> Option<Self> {
        match name {
            "concurrency-add-remove" => Some(Self::ConcurrencyAddRemove),
            "create-race" => Some(Self::CreateRace),
            "remove-race" => Some(Self::RemoveRace),
            "normal-200" => Some(Self::Normal200),
            "devid-reuse-200" => Some(Self::DevidReuse200),
            "session-close-200" => Some(Self::SessionClose200),
            "close-remove-race" => Some(Self::CloseRemoveRace),
            "system-eject-200" => Some(Self::SystemEject200),
            "hold" => Some(Self::Hold),
            _ => None,
        }
    }

    pub(crate) fn usage(self) -> &'static str {
        match self {
            Self::ConcurrencyAddRemove => {
                "concurrency-add-remove [threads=<n>] [rounds=<n>] [delay_ms=<ms>] [size=<mib>] [disposition=adopt|discard] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
            Self::CreateRace => {
                "create-race [threads=<n>] [devid=<id>] [rounds=<n>] [size=<mib>] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
            Self::RemoveRace => {
                "remove-race [threads=<n>] [rounds=<n>] [size=<mib>] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
            Self::Normal200 => {
                "normal-200 [rounds=<n>] [size=<mib>] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
            Self::DevidReuse200 => {
                "devid-reuse-200 [rounds=<n>] [devid=<id>] [size=<mib>] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
            Self::SessionClose200 => {
                "session-close-200 [rounds=<n>] [size=<mib>] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
            Self::CloseRemoveRace => {
                "close-remove-race [rounds=<n>] [size=<mib>] [threads=2] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
            Self::SystemEject200 => {
                "system-eject-200 [rounds=<n>] [size=<mib>] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
            Self::Hold => {
                "hold [disks=<n>] [size=<mib>] [name_prefix=<prefix>] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
        }
    }

    pub(crate) fn description(self) -> &'static str {
        match self {
            Self::ConcurrencyAddRemove => {
                "per-thread create/remove loop; rounds=0 runs until test stop"
            }
            Self::CreateRace => {
                "multiple threads race one fixed devid each round; exactly one winner is removed"
            }
            Self::RemoveRace => {
                "create one disk per round, then remove it concurrently; expects one Ok(Some)"
            }
            Self::Normal200 => "single-thread create/remove rounds with per-round latency",
            Self::DevidReuse200 => "create/remove rounds pinned to one devid",
            Self::SessionClose200 => {
                "create, close the session, reopen, and verify no disk remains"
            }
            Self::CloseRemoveRace => "one thread closes/reopens while another creates/removes",
            Self::SystemEject200 => {
                "create a disk, issue START STOP UNIT(LoEj=1) to its physical drive, wait for removal; requires administrator"
            }
            Self::Hold => {
                "create uniquely named disks and keep them until test stop for external I/O"
            }
        }
    }
}

pub(crate) const ALL_TEST_KINDS: [TestKind; 9] = [
    TestKind::ConcurrencyAddRemove,
    TestKind::CreateRace,
    TestKind::RemoveRace,
    TestKind::Normal200,
    TestKind::DevidReuse200,
    TestKind::SessionClose200,
    TestKind::CloseRemoveRace,
    TestKind::SystemEject200,
    TestKind::Hold,
];

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum StagingDisposition {
    Adopt,
    Discard,
}

impl StagingDisposition {
    pub(crate) fn text(self) -> &'static str {
        match self {
            Self::Adopt => "adopt",
            Self::Discard => "discard",
        }
    }
}

#[derive(Debug, Clone)]
pub(crate) struct TestConfig {
    pub(crate) kind: TestKind,
    pub(crate) threads: usize,
    pub(crate) rounds: u64,
    pub(crate) delay_ms: u64,
    pub(crate) size_bytes: u64,
    pub(crate) disposition: StagingDisposition,
    pub(crate) device_id: Option<u32>,
    pub(crate) name_prefix: String,
    pub(crate) disks: usize,
    pub(crate) stall_ms: u64,
    pub(crate) abort_on_stall: bool,
}

impl TestConfig {
    pub(crate) fn defaults(kind: TestKind) -> Self {
        let (threads, rounds, default_device_id) = match kind {
            TestKind::ConcurrencyAddRemove => (8, 0, None),
            TestKind::CreateRace => (8, 0, Some(1)),
            TestKind::RemoveRace => (8, 0, None),
            TestKind::Normal200 => (1, 200, None),
            TestKind::DevidReuse200 => (1, 200, Some(1)),
            TestKind::SessionClose200 => (1, 200, None),
            TestKind::CloseRemoveRace => (2, 200, None),
            TestKind::SystemEject200 => (1, 200, None),
            TestKind::Hold => (1, 0, None),
        };
        Self {
            kind,
            threads,
            rounds,
            delay_ms: 0,
            size_bytes: 1024 * 1024,
            disposition: StagingDisposition::Adopt,
            device_id: default_device_id,
            name_prefix: "ydtest".to_string(),
            disks: 4,
            stall_ms: 5000,
            abort_on_stall: false,
        }
    }

    pub(crate) fn worker_count(&self) -> usize {
        match self.kind {
            TestKind::ConcurrencyAddRemove => self.threads,
            TestKind::CloseRemoveRace => 2,
            _ => 1,
        }
    }

    pub(crate) fn requires_empty_backend(&self) -> bool {
        matches!(
            self.kind,
            TestKind::SessionClose200 | TestKind::CloseRemoveRace
        )
    }

    pub(crate) fn requires_free_device_id(&self) -> Option<u32> {
        match self.kind {
            TestKind::CreateRace | TestKind::DevidReuse200 => self.device_id,
            _ => None,
        }
    }
}

#[derive(Debug, Clone)]
pub(crate) enum TestCommand {
    Run(TestConfig),
    Stop,
    Status,
    List,
}

#[derive(Default)]
pub(crate) struct TestCounters {
    pub(crate) create_attempts: AtomicU64,
    pub(crate) created: AtomicU64,
    pub(crate) create_retries: AtomicU64,
    pub(crate) create_contended: AtomicU64,
    pub(crate) remove_attempts: AtomicU64,
    pub(crate) removed: AtomicU64,
    pub(crate) remove_none: AtomicU64,
    pub(crate) remove_retries: AtomicU64,
    pub(crate) errors: AtomicU64,
    pub(crate) rounds_completed: AtomicU64,
    pub(crate) open_failures: AtomicU64,
}

#[derive(Default)]
struct ErrorState {
    last: Option<String>,
    fatal: Option<String>,
}

pub(crate) struct HoldEntry {
    pub(crate) index: usize,
    pub(crate) device_id: u32,
    pub(crate) friendly_name: String,
    pub(crate) removed: AtomicBool,
}

pub(crate) struct TestRun {
    pub(crate) config: TestConfig,
    pub(crate) context: Arc<SessionSlot>,
    started: Instant,
    pub(crate) is_stop: AtomicBool,
    pub(crate) finished: AtomicBool,
    pub(crate) threads_alive: AtomicUsize,
    pub(crate) counters: TestCounters,
    pub(crate) last_latency_us: AtomicU64,
    pub(crate) max_latency_us: AtomicU64,
    last_progress_ms: AtomicU64,
    errors: Mutex<ErrorState>,
    pub(crate) handles: Mutex<Vec<std::thread::JoinHandle<()>>>,
    pub(crate) hold_entries: Vec<OnceLock<HoldEntry>>,
    fatal_dumped: AtomicBool,
    pub(crate) stall_reported: AtomicBool,
}

impl TestRun {
    pub(crate) fn new(config: TestConfig, context: Arc<SessionSlot>, worker_count: usize) -> Self {
        let hold_slots = if config.kind == TestKind::Hold {
            config.disks
        } else {
            0
        };
        Self {
            config,
            context,
            started: Instant::now(),
            is_stop: AtomicBool::new(false),
            finished: AtomicBool::new(false),
            threads_alive: AtomicUsize::new(worker_count),
            counters: TestCounters::default(),
            last_latency_us: AtomicU64::new(0),
            max_latency_us: AtomicU64::new(0),
            last_progress_ms: AtomicU64::new(0),
            errors: Mutex::new(ErrorState::default()),
            handles: Mutex::new(Vec::new()),
            hold_entries: (0..hold_slots).map(|_| OnceLock::new()).collect(),
            fatal_dumped: AtomicBool::new(false),
            stall_reported: AtomicBool::new(false),
        }
    }

    pub(crate) fn is_stop(&self) -> bool {
        self.is_stop.load(Ordering::Acquire)
    }

    pub(crate) fn is_finished(&self) -> bool {
        self.finished.load(Ordering::Acquire)
    }

    pub(crate) fn threads_alive(&self) -> usize {
        self.threads_alive.load(Ordering::Acquire)
    }

    pub(crate) fn elapsed_millis(&self) -> u64 {
        u64::try_from(self.started.elapsed().as_millis()).unwrap_or(u64::MAX)
    }

    pub(crate) fn note_progress(&self) {
        self.last_progress_ms
            .store(self.elapsed_millis(), Ordering::Relaxed);
    }

    pub(crate) fn last_progress_ms(&self) -> u64 {
        self.last_progress_ms.load(Ordering::Relaxed)
    }

    pub(crate) fn progress_age_ms(&self) -> u64 {
        self.elapsed_millis()
            .saturating_sub(self.last_progress_ms.load(Ordering::Relaxed))
    }

    pub(crate) fn record_latency(&self, elapsed: Duration) {
        let micros = u64::try_from(elapsed.as_micros()).unwrap_or(u64::MAX);
        self.last_latency_us.store(micros, Ordering::Relaxed);
        self.max_latency_us.fetch_max(micros, Ordering::Relaxed);
    }

    pub(crate) fn note_error(&self, text: impl Into<String>) {
        let mut errors = self
            .errors
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        errors.last = Some(text.into());
    }

    pub(crate) fn has_fatal(&self) -> bool {
        self.errors
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .fatal
            .is_some()
    }

    pub(crate) fn last_and_fatal_error(&self) -> (Option<String>, Option<String>) {
        let errors = self
            .errors
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        (errors.last.clone(), errors.fatal.clone())
    }

    pub(crate) fn is_stalled(&self) -> bool {
        self.stall_reported.load(Ordering::Relaxed)
            || (!self.is_finished()
                && !self.is_stop()
                && self.progress_age_ms() >= self.config.stall_ms)
    }

    pub(crate) fn request_stop(&self) {
        self.is_stop.store(true, Ordering::Release);
    }

    pub(crate) fn set_fatal(&self, message: String) {
        let mut errors = self
            .errors
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if errors.fatal.is_none() {
            errors.fatal = Some(message.clone());
        }
        errors.last = Some(message);
        drop(errors);
        self.is_stop.store(true, Ordering::Release);
    }

    pub(crate) fn fail_and_dump(&self, message: String) {
        self.set_fatal(message.clone());
        if self.fatal_dumped.swap(true, Ordering::AcqRel) {
            return;
        }
        println!("test_fatal {message}");
        print_status(self);
        print_fatal_backend(self);
    }
}

pub(crate) struct AliveGuard(pub(crate) Arc<TestRun>);

impl Drop for AliveGuard {
    fn drop(&mut self) {
        let previous = self.0.threads_alive.fetch_sub(1, Ordering::AcqRel);
        if previous == 1 {
            self.0.finished.store(true, Ordering::Release);
        }
    }
}

/// Release gate for per-round race threads. Unlike a fixed `Barrier`, a spawn
/// failure can abort the gate and release participants that already arrived,
/// so `test stop` never hangs on a barrier that can no longer be completed.
pub(crate) struct StartGate {
    state: Mutex<StartGateState>,
    changed: Condvar,
}

#[derive(Default)]
struct StartGateState {
    ready: usize,
    target: usize,
    aborted: bool,
}

impl StartGate {
    pub(crate) fn new(target: usize) -> Self {
        Self {
            state: Mutex::new(StartGateState {
                target,
                ..StartGateState::default()
            }),
            changed: Condvar::new(),
        }
    }

    /// Marks this thread ready and waits until every participant arrived.
    /// Returns false when the gate was aborted (for example on spawn failure).
    pub(crate) fn mark_ready_and_wait(&self) -> bool {
        let mut state = self
            .state
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if state.aborted {
            return false;
        }
        state.ready = state.ready.saturating_add(1);
        self.changed.notify_all();
        while !state.aborted && state.ready < state.target {
            state = self
                .changed
                .wait(state)
                .unwrap_or_else(std::sync::PoisonError::into_inner);
        }
        !state.aborted
    }

    pub(crate) fn abort(&self) {
        let mut state = self
            .state
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        state.aborted = true;
        self.changed.notify_all();
    }
}

pub(crate) fn panic_message(payload: &(dyn std::any::Any + Send)) -> String {
    if let Some(text) = payload.downcast_ref::<&str>() {
        (*text).to_string()
    } else if let Some(text) = payload.downcast_ref::<String>() {
        text.clone()
    } else {
        "non-string panic payload".to_string()
    }
}

pub(crate) fn disk_config(
    device_id: Option<u32>,
    friendly_name: Option<&str>,
) -> backend_rust::DiskParams {
    let mut config = backend_rust::DiskParams {
        device_id,
        ..backend_rust::DiskParams::default()
    };
    if let Some(friendly_name) = friendly_name {
        config.friendly_name = friendly_name.to_string();
    }
    config
}

pub(crate) fn create_media(size_bytes: u64) -> AppResult<Arc<dyn backend_rust::Media>> {
    crate::backend::dense_memory_media(size_bytes, true)
}
