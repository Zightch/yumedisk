//! Permanent backend stress-test command surface.
//!
//! A test owns the backend while its worker threads run. Threads never take the
//! `CliHost` business lock: they share the `Arc<BackendContext>` captured when
//! the test starts. Shared state is intentionally limited to `is_stop`, atomic
//! counters/timings/progress, one mutex for diagnostic error text, one mutex for
//! join handles, and one mutex for the hold-disk name table.

use std::collections::BTreeMap;
use std::panic::AssertUnwindSafe;
use std::panic::catch_unwind;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::OnceLock;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::thread;
use std::thread::JoinHandle;
use std::time::Duration;
use std::time::Instant;

use backend_rust::DiskParams;
use backend_rust::Media;
use backend_rust::RemovePolicy;
use host_media::DenseMemoryMedia;

use crate::cli::host::AppResult;
use crate::cli::host::SessionSlot;
use crate::cli::host::create_error_code;

mod eject;
mod parse;

pub(crate) use self::parse::parse_test_command;

const APP_KERNEL_DEVICE_BUSY: u32 = 0x8000_0011;
const NT_STATUS_ALREADY_EXISTS: u32 = 0xC000_0035;
const NT_STATUS_DELETE_PENDING: u32 = 0xC000_0056;
const STOP_JOIN_TIMEOUT: Duration = Duration::from_secs(5);
const WATCHDOG_INTERVAL: Duration = Duration::from_millis(500);
const FATAL_LOG_LINES: usize = 48;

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

impl TestConfig {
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
                "test concurrency-add-remove [threads=<n>] [rounds=<n>] [delay_ms=<ms>] [size=<mib>] [disposition=adopt|discard] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
            Self::CreateRace => {
                "test create-race [threads=<n>] [devid=<id>] [rounds=<n>] [size=<mib>] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
            Self::RemoveRace => {
                "test remove-race [threads=<n>] [rounds=<n>] [size=<mib>] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
            Self::Normal200 => {
                "test normal-200 [rounds=<n>] [size=<mib>] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
            Self::DevidReuse200 => {
                "test devid-reuse-200 [rounds=<n>] [devid=<id>] [size=<mib>] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
            Self::SessionClose200 => {
                "test session-close-200 [rounds=<n>] [size=<mib>] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
            Self::CloseRemoveRace => {
                "test close-remove-race [rounds=<n>] [size=<mib>] [threads=2] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
            Self::SystemEject200 => {
                "test system-eject-200 [rounds=<n>] [size=<mib>] [stall_ms=<ms>] [abort_on_stall=<bool>]"
            }
            Self::Hold => {
                "test hold [disks=<n>] [size=<mib>] [name_prefix=<prefix>] [stall_ms=<ms>] [abort_on_stall=<bool>]"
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

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum StagingDisposition {
    Adopt,
    Discard,
}

impl StagingDisposition {
    fn text(self) -> &'static str {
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

    fn worker_count(&self) -> usize {
        match self.kind {
            TestKind::ConcurrencyAddRemove => self.threads,
            TestKind::CloseRemoveRace => 2,
            _ => 1,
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

pub(crate) struct TestManager {
    active: Mutex<Option<Arc<TestRun>>>,
}

impl Default for TestManager {
    fn default() -> Self {
        Self::new()
    }
}

impl TestManager {
    pub(crate) fn new() -> Self {
        Self {
            active: Mutex::new(None),
        }
    }

    /// Starts a test. The shell only holds the host lock long enough to clone
    /// the backend Arc before this call; test threads never see the host mutex.
    pub(crate) fn start(&self, config: TestConfig, context: Arc<SessionSlot>) -> AppResult<()> {
        let mut active = self
            .active
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if let Some(existing) = active.as_ref() {
            if existing.threads_alive() > 0 || !existing.is_finished() {
                return Err(format!(
                    "test already running: {} (use test stop first)",
                    existing.config.kind.command_name()
                ));
            }
        }
        let worker_count = config.worker_count();
        let run = Arc::new(TestRun::new(config, context, worker_count));
        if let Err(error) = spawn_initial_workers(&run) {
            run.is_stop.store(true, Ordering::Release);
            return Err(error);
        }
        spawn_watchdog(&run);
        *active = Some(Arc::clone(&run));
        drop(active);
        print_start(&run);
        Ok(())
    }

    /// Requests stop and joins with a bounded wait. On timeout the run and its
    /// handles are retained so a later `test stop` can join them.
    pub(crate) fn stop(&self) -> AppResult<()> {
        let run = self
            .active
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .clone();
        let Some(run) = run else {
            println!("test_stop state=idle reason=no-active-test");
            return Ok(());
        };
        run.is_stop.store(true, Ordering::Release);
        let deadline = Instant::now() + STOP_JOIN_TIMEOUT;
        while run.threads_alive() > 0 && Instant::now() < deadline {
            thread::sleep(Duration::from_millis(10));
        }
        let alive = run.threads_alive();
        if alive > 0 {
            println!(
                "test_stop state=timed_out threads_still_running={alive} timeout_ms={}",
                STOP_JOIN_TIMEOUT.as_millis()
            );
            return Ok(());
        }
        let handles = {
            let mut handles = run
                .handles
                .lock()
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            std::mem::take(&mut *handles)
        };
        let joined = handles.len();
        for handle in handles {
            let _ = handle.join();
        }
        run.finished.store(true, Ordering::Release);
        println!("test_stop state=joined joined_threads={joined}");
        Ok(())
    }

    /// Called on shell exit before diagnostics and the backend are torn down.
    pub(crate) fn shutdown(&self) {
        let has_active = self
            .active
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .is_some();
        if !has_active {
            return;
        }
        if let Err(error) = self.stop() {
            eprintln!("test shutdown failed: {error}");
        }
    }

    pub(crate) fn status(&self) -> AppResult<()> {
        let run = self
            .active
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .clone();
        match run {
            Some(run) => print_status(&run),
            None => println!("test_status state=idle reason=no-test-has-run"),
        }
        Ok(())
    }

    /// Normal create/remove commands are rejected while a test still owns the
    /// backend. A finished run no longer owns it, even if it left a disk behind
    /// for inspection.
    pub(crate) fn owns_backend(&self) -> bool {
        self.active
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .as_ref()
            .is_some_and(|run| run.threads_alive() > 0 || !run.is_finished())
    }
}

pub(crate) fn list_lines() -> Vec<String> {
    let mut lines = vec!["test subcommands:".to_string()];
    for kind in [
        TestKind::ConcurrencyAddRemove,
        TestKind::CreateRace,
        TestKind::RemoveRace,
        TestKind::Normal200,
        TestKind::DevidReuse200,
        TestKind::SessionClose200,
        TestKind::CloseRemoveRace,
        TestKind::SystemEject200,
        TestKind::Hold,
    ] {
        lines.push(format!(
            "  {:<24} {}",
            kind.command_name(),
            kind.description()
        ));
        lines.push(format!("    {}", kind.usage()));
    }
    lines.push(
        "  pause-renegotiate        unsupported: requires a server environment (not implemented)"
            .to_string(),
    );
    lines.push(
        "  network-reconnect        unsupported: requires a server environment (not implemented)"
            .to_string(),
    );
    lines.push("test stop".to_string());
    lines.push("test status".to_string());
    lines.push("test list".to_string());
    lines
}

#[derive(Default)]
struct TestCounters {
    create_attempts: AtomicU64,
    created: AtomicU64,
    create_retries: AtomicU64,
    create_contended: AtomicU64,
    remove_attempts: AtomicU64,
    removed: AtomicU64,
    remove_none: AtomicU64,
    remove_retries: AtomicU64,
    errors: AtomicU64,
    rounds_completed: AtomicU64,
    open_failures: AtomicU64,
}

#[derive(Default)]
struct ErrorState {
    last: Option<String>,
    fatal: Option<String>,
}

struct HoldEntry {
    index: usize,
    device_id: u32,
    friendly_name: String,
    removed: AtomicBool,
}

struct TestRun {
    config: TestConfig,
    context: Arc<SessionSlot>,
    started: Instant,
    is_stop: AtomicBool,
    finished: AtomicBool,
    threads_alive: AtomicUsize,
    counters: TestCounters,
    last_latency_us: AtomicU64,
    max_latency_us: AtomicU64,
    last_progress_ms: AtomicU64,
    errors: Mutex<ErrorState>,
    handles: Mutex<Vec<JoinHandle<()>>>,
    hold_entries: Vec<OnceLock<HoldEntry>>,
    fatal_dumped: AtomicBool,
    stall_reported: AtomicBool,
}

impl TestRun {
    fn new(config: TestConfig, context: Arc<SessionSlot>, worker_count: usize) -> Self {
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

    fn is_stop(&self) -> bool {
        self.is_stop.load(Ordering::Acquire)
    }

    fn is_finished(&self) -> bool {
        self.finished.load(Ordering::Acquire)
    }

    fn threads_alive(&self) -> usize {
        self.threads_alive.load(Ordering::Acquire)
    }

    fn elapsed_millis(&self) -> u64 {
        u64::try_from(self.started.elapsed().as_millis()).unwrap_or(u64::MAX)
    }

    fn note_progress(&self) {
        self.last_progress_ms
            .store(self.elapsed_millis(), Ordering::Relaxed);
    }

    fn progress_age_ms(&self) -> u64 {
        self.elapsed_millis()
            .saturating_sub(self.last_progress_ms.load(Ordering::Relaxed))
    }

    fn record_latency(&self, elapsed: Duration) {
        let micros = u64::try_from(elapsed.as_micros()).unwrap_or(u64::MAX);
        self.last_latency_us.store(micros, Ordering::Relaxed);
        self.max_latency_us.fetch_max(micros, Ordering::Relaxed);
    }

    fn note_error(&self, text: impl Into<String>) {
        let mut errors = self
            .errors
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        errors.last = Some(text.into());
    }

    fn has_fatal(&self) -> bool {
        self.errors
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .fatal
            .is_some()
    }

    fn is_stalled(&self) -> bool {
        self.stall_reported.load(Ordering::Relaxed)
            || (!self.is_finished()
                && !self.is_stop()
                && self.progress_age_ms() >= self.config.stall_ms)
    }

    fn request_stop(&self) {
        self.is_stop.store(true, Ordering::Release);
    }

    fn set_fatal(&self, message: String) {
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

    fn fail_and_dump(&self, message: String) {
        self.set_fatal(message.clone());
        if self.fatal_dumped.swap(true, Ordering::AcqRel) {
            return;
        }
        println!("test_fatal {message}");
        print_status(self);
        print_fatal_backend(self);
    }
}

struct AliveGuard(Arc<TestRun>);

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
struct StartGate {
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
    fn new(target: usize) -> Self {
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
    fn mark_ready_and_wait(&self) -> bool {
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

    fn abort(&self) {
        let mut state = self
            .state
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        state.aborted = true;
        self.changed.notify_all();
    }
}

fn panic_message(payload: &(dyn std::any::Any + Send)) -> String {
    if let Some(text) = payload.downcast_ref::<&str>() {
        (*text).to_string()
    } else if let Some(text) = payload.downcast_ref::<String>() {
        text.clone()
    } else {
        "non-string panic payload".to_string()
    }
}

fn spawn_tracked(
    run: &Arc<TestRun>,
    name: String,
    body: impl FnOnce(Arc<TestRun>) + Send + 'static,
) -> Result<(), String> {
    let run_thread = Arc::clone(run);
    let handle = thread::Builder::new()
        .name(name)
        .spawn(move || {
            let guard = AliveGuard(Arc::clone(&run_thread));
            let body_run = Arc::clone(&run_thread);
            if let Err(payload) = catch_unwind(AssertUnwindSafe(|| body(body_run))) {
                run_thread.fail_and_dump(format!(
                    "test thread panic: {}",
                    panic_message(payload.as_ref())
                ));
            }
            drop(guard);
        })
        .map_err(|error| format!("cannot spawn test thread: {error}"))?;
    run.handles
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner)
        .push(handle);
    Ok(())
}

fn spawn_round_thread(
    run: &Arc<TestRun>,
    name: String,
    body: impl FnOnce(Arc<TestRun>) + Send + 'static,
) -> Result<JoinHandle<()>, String> {
    run.threads_alive.fetch_add(1, Ordering::AcqRel);
    let run_thread = Arc::clone(run);
    match thread::Builder::new().name(name).spawn(move || {
        let guard = AliveGuard(Arc::clone(&run_thread));
        let body_run = Arc::clone(&run_thread);
        if let Err(payload) = catch_unwind(AssertUnwindSafe(|| body(body_run))) {
            run_thread.fail_and_dump(format!(
                "test thread panic: {}",
                panic_message(payload.as_ref())
            ));
        }
        drop(guard);
    }) {
        Ok(handle) => Ok(handle),
        Err(error) => {
            run.threads_alive.fetch_sub(1, Ordering::AcqRel);
            Err(format!("cannot spawn test round thread: {error}"))
        }
    }
}

fn spawn_initial_workers(run: &Arc<TestRun>) -> Result<(), String> {
    let kind = run.config.kind;
    let result = match kind {
        TestKind::ConcurrencyAddRemove => {
            let mut result = Ok(());
            for index in 0..run.config.threads {
                if let Err(error) =
                    spawn_tracked(run, format!("test-concurrency-{index}"), move |run| {
                        run_concurrency_add_remove(&run)
                    })
                {
                    result = Err(error);
                    break;
                }
            }
            result
        }
        TestKind::CreateRace => spawn_tracked(run, "test-create-race".to_string(), move |run| {
            run_create_race(&run)
        }),
        TestKind::RemoveRace => spawn_tracked(run, "test-remove-race".to_string(), move |run| {
            run_remove_race(&run)
        }),
        TestKind::Normal200 => spawn_tracked(run, "test-normal-200".to_string(), move |run| {
            run_normal_rounds(&run)
        }),
        TestKind::DevidReuse200 => {
            spawn_tracked(run, "test-devid-reuse-200".to_string(), move |run| {
                run_normal_rounds(&run)
            })
        }
        TestKind::SessionClose200 => {
            spawn_tracked(run, "test-session-close-200".to_string(), move |run| {
                run_session_close_rounds(&run)
            })
        }
        TestKind::CloseRemoveRace => {
            let mut result =
                spawn_tracked(run, "test-close-remove-lifecycle".to_string(), move |run| {
                    run_close_remove_lifecycle(&run)
                });
            if result.is_ok() {
                result = spawn_tracked(run, "test-close-remove-worker".to_string(), move |run| {
                    run_close_remove_worker(&run)
                });
            }
            result
        }
        TestKind::SystemEject200 => {
            spawn_tracked(run, "test-system-eject-200".to_string(), move |run| {
                run_system_eject_rounds(&run)
            })
        }
        TestKind::Hold => spawn_tracked(run, "test-hold".to_string(), move |run| run_hold(&run)),
    };
    if result.is_err() {
        run.is_stop.store(true, Ordering::Release);
    }
    result
}

fn spawn_watchdog(run: &Arc<TestRun>) {
    let run_thread = Arc::clone(run);
    let handle = thread::Builder::new()
        .name("test-watchdog".to_string())
        .spawn(move || watchdog_loop(run_thread));
    if let Ok(handle) = handle {
        run.handles
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .push(handle);
    }
}

fn watchdog_loop(run: Arc<TestRun>) {
    loop {
        if run.is_stop() || run.is_finished() || run.threads_alive() == 0 {
            return;
        }
        if run.is_stalled() && !run.stall_reported.swap(true, Ordering::AcqRel) {
            /* Signal stop before rendering the scene: the snapshot query may
            block behind the very teardown that caused the stall. */
            if run.config.abort_on_stall {
                run.set_fatal(format!(
                    "watchdog stalled for {}ms (limit {}ms)",
                    run.progress_age_ms(),
                    run.config.stall_ms
                ));
            }
            println!(
                "test_watchdog state=stalled age_ms={} stall_ms={} abort_on_stall={}",
                run.progress_age_ms(),
                run.config.stall_ms,
                run.config.abort_on_stall
            );
            print_status(&run);
            if run.config.abort_on_stall {
                return;
            }
        }
        thread::sleep(WATCHDOG_INTERVAL);
    }
}

fn create_media(size_bytes: u64) -> Result<Arc<dyn Media>, String> {
    DenseMemoryMedia::new(size_bytes)
        .map(|media| Arc::new(media) as Arc<dyn Media>)
        .map_err(|error| error.to_string())
}

fn disk_config(run: &TestRun, device_id: Option<u32>, friendly_name: Option<&str>) -> DiskParams {
    let _ = run;
    let mut config = DiskParams {
        device_id,
        ..DiskParams::default()
    };
    if let Some(friendly_name) = friendly_name {
        config.friendly_name = friendly_name.to_string();
    }
    config
}

/// 建盘：没有打开的会话按 `session-not-open` 返回，其余错误翻译成旧测试使用的错误文本。
fn try_create(
    run: &TestRun,
    params: DiskParams,
    media: Arc<dyn Media>,
) -> Result<u32, (String, Arc<dyn Media>)> {
    let Some(session) = run.context.current() else {
        return Err(("session-not-open".to_string(), media));
    };
    match session.create_disk(params, media) {
        Ok(disk) => Ok(disk.device_id()),
        Err(error) => {
            let code = create_error_code(&error.kind);
            let media = error.into_media().expect("failed create returns media");
            Err((code, media))
        }
    }
}

fn is_hex_code(text: &str, code: u32) -> bool {
    text.eq_ignore_ascii_case(&format!("0x{code:08X}"))
}

fn is_retryable_create(kind: TestKind, text: &str) -> bool {
    if matches!(text, "no-free-devid" | "devid-already-exists") {
        return true;
    }
    if is_hex_code(text, APP_KERNEL_DEVICE_BUSY) || is_hex_code(text, NT_STATUS_ALREADY_EXISTS) {
        return true;
    }
    /* 系统移除的 DeviceRemoved 还没被应用消费时，同 devid 建盘按契约返回
       DELETE_PENDING；应用消费后即可重试。 */
    if kind == TestKind::SystemEject200 && is_hex_code(text, NT_STATUS_DELETE_PENDING) {
        return true;
    }
    kind == TestKind::CloseRemoveRace && matches!(text, "session-not-open" | "session-closing")
}

fn is_contended_create(text: &str) -> bool {
    text == "devid-already-exists"
        || is_hex_code(text, APP_KERNEL_DEVICE_BUSY)
        || is_hex_code(text, NT_STATUS_ALREADY_EXISTS)
}

fn is_retryable_remove(kind: TestKind, code: &str) -> bool {
    /* AK_STATUS_NOT_FOUND 表示句柄已被 sweep/close retire，盘已经不存在，
       不是可重试错误；BackendRust 会把它按成功清理。 */
    if code == format!("remove-failed(0x{APP_KERNEL_DEVICE_BUSY:08X})") || code == "disk-creating" {
        return true;
    }
    code == "session-closing" && kind == TestKind::CloseRemoveRace
}

fn backoff(retries: u64) {
    thread::sleep(Duration::from_millis(retries % 10 + 1));
}

/// Creates a disk, retrying only the classified transient errors. Returns
/// `None` when the run stopped or a fatal error was reported.
fn create_with_retry(
    run: &TestRun,
    device_id: Option<u32>,
    friendly_name: Option<&str>,
) -> Option<u32> {
    let media = match create_media(run.config.size_bytes) {
        Ok(media) => media,
        Err(error) => {
            run.counters.errors.fetch_add(1, Ordering::Relaxed);
            run.fail_and_dump(format!(
                "dense-memory-media size={} failed: {error}",
                run.config.size_bytes
            ));
            return None;
        }
    };
    let mut media = media;
    let mut retries = 0u64;
    loop {
        if run.is_stop() {
            return None;
        }
        run.counters.create_attempts.fetch_add(1, Ordering::Relaxed);
        match try_create(run, disk_config(run, device_id, friendly_name), media) {
            Ok(device_id) => {
                run.counters.created.fetch_add(1, Ordering::Relaxed);
                run.note_progress();
                return Some(device_id);
            }
            Err((error_text, returned)) => {
                media = returned;
                if is_retryable_create(run.config.kind, &error_text) {
                    run.counters.create_retries.fetch_add(1, Ordering::Relaxed);
                    run.note_error(format!("create-retry: {error_text}"));
                    backoff(retries);
                    retries = retries.saturating_add(1);
                    continue;
                }
                run.counters.errors.fetch_add(1, Ordering::Relaxed);
                run.fail_and_dump(format!(
                    "create devid={} failed: {error_text}",
                    device_id
                        .map(|device_id| device_id.to_string())
                        .unwrap_or_else(|| "auto".to_string())
                ));
                return None;
            }
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum RemoveOutcome {
    Removed,
    AlreadyGone,
}

/// Removes one disk, retrying classified transient errors. `respect_stop`
/// makes the helper abort when a test stop is requested; hold cleanup disables
/// that so disks are still released after stop.
fn remove_with_retry(
    run: &TestRun,
    device_id: u32,
    disposition: StagingDisposition,
    respect_stop: bool,
) -> Option<RemoveOutcome> {
    let mut retries = 0u64;
    loop {
        if respect_stop && run.is_stop() {
            return None;
        }
        run.counters.remove_attempts.fetch_add(1, Ordering::Relaxed);
        let result = match disposition {
            StagingDisposition::Adopt => run.context.remove_disk(device_id, RemovePolicy::Adopt),
            StagingDisposition::Discard => {
                run.context.remove_disk(device_id, RemovePolicy::Discard)
            }
        };
        match result {
            Ok(Some(media)) => {
                drop(media);
                run.counters.removed.fetch_add(1, Ordering::Relaxed);
                run.note_progress();
                return Some(RemoveOutcome::Removed);
            }
            Ok(None) => {
                run.counters.remove_none.fetch_add(1, Ordering::Relaxed);
                run.note_progress();
                return Some(RemoveOutcome::AlreadyGone);
            }
            Err(code) => {
                if is_retryable_remove(run.config.kind, &code) {
                    run.counters.remove_retries.fetch_add(1, Ordering::Relaxed);
                    run.note_error(format!("remove-retry: {code}"));
                    backoff(retries);
                    retries = retries.saturating_add(1);
                    continue;
                }
                run.counters.errors.fetch_add(1, Ordering::Relaxed);
                run.fail_and_dump(format!("remove devid={device_id} failed: {code}"));
                return None;
            }
        }
    }
}

fn remove_once_best_effort(run: &TestRun, device_id: u32, disposition: StagingDisposition) {
    let _ = match disposition {
        StagingDisposition::Adopt => run.context.remove_disk(device_id, RemovePolicy::Adopt),
        StagingDisposition::Discard => run.context.remove_disk(device_id, RemovePolicy::Discard),
    };
}

fn run_concurrency_add_remove(run: &TestRun) {
    let rounds = run.config.rounds;
    let mut completed = 0u64;
    while !run.is_stop() && (rounds == 0 || completed < rounds) {
        let started = Instant::now();
        let Some(device_id) = create_with_retry(run, None, None) else {
            return;
        };
        if run.config.delay_ms > 0 {
            thread::sleep(Duration::from_millis(run.config.delay_ms));
        }
        if remove_with_retry(run, device_id, run.config.disposition, true).is_none() {
            return;
        }
        completed = completed.saturating_add(1);
        run.counters
            .rounds_completed
            .fetch_add(1, Ordering::Relaxed);
        run.record_latency(started.elapsed());
        run.note_progress();
    }
}

fn run_normal_rounds(run: &TestRun) {
    let rounds = run.config.rounds;
    let device_id = run.config.device_id;
    let mut completed = 0u64;
    while !run.is_stop() && (rounds == 0 || completed < rounds) {
        let started = Instant::now();
        let Some(device_id) = create_with_retry(run, device_id, None) else {
            return;
        };
        if remove_with_retry(run, device_id, StagingDisposition::Adopt, true).is_none() {
            return;
        }
        completed = completed.saturating_add(1);
        run.counters
            .rounds_completed
            .fetch_add(1, Ordering::Relaxed);
        run.record_latency(started.elapsed());
        run.note_progress();
    }
}

fn run_session_close_rounds(run: &TestRun) {
    let rounds = run.config.rounds;
    let mut completed = 0u64;
    while !run.is_stop() && (rounds == 0 || completed < rounds) {
        let started = Instant::now();
        let Some(_device_id) = create_with_retry(run, None, None) else {
            return;
        };
        run.context.close();
        if !reopen_after_close(run) {
            return;
        }
        let disks = run.context.snapshot_disks();
        if !disks.is_empty() {
            run.counters.errors.fetch_add(1, Ordering::Relaxed);
            run.fail_and_dump(format!(
                "session-close left {} managed disk(s): {}",
                disks.len(),
                disks
                    .iter()
                    .map(|disk| format!("{}:{}", disk.device_id, disk.lifecycle_text))
                    .collect::<Vec<_>>()
                    .join(",")
            ));
            return;
        }
        completed = completed.saturating_add(1);
        run.counters
            .rounds_completed
            .fetch_add(1, Ordering::Relaxed);
        run.record_latency(started.elapsed());
        run.note_progress();
    }
}

fn run_system_eject_rounds(run: &TestRun) {
    let rounds = run.config.rounds;
    let mut completed = 0u64;
    while !run.is_stop() && (rounds == 0 || completed < rounds) {
        let started = Instant::now();
        /* 上一轮的系统移除可能还留着旧 PnP 节点；同一 devid 复用时先等它消失，
           否则本轮会找到旧 PDO 并收到 CHECK CONDITION。 */
        if !eject::wait_no_yume_drive(Duration::from_secs(15)) {
            run.counters.errors.fetch_add(1, Ordering::Relaxed);
            run.fail_and_dump(
                "system-eject: previous YumeDisk device did not disappear in 15s".to_string(),
            );
            return;
        }
        let name = format!("ydeject-{completed}");
        /* 不连续复用同一 devid：端口对旧 unit 的系统移除可能在应用已经建好
           新盘之后才送到，按 devid 号会把新盘当成旧实例拆掉。真实宿主也应
           避免刚被系统移除的 devid 立刻复用。 */
        let device_id = 1 + (completed % 8) as u32;
        if create_with_retry(run, Some(device_id), Some(&name)).is_none() {
            return;
        }
        let drive = match eject::find_yume_drive(Duration::from_secs(15)) {
            Ok(drive) => drive,
            Err(error) => {
                run.counters.errors.fetch_add(1, Ordering::Relaxed);
                run.fail_and_dump(format!("system-eject devid={device_id}: {error}"));
                return;
            }
        };
        if let Err(error) = eject::eject_drive(drive) {
            run.counters.errors.fetch_add(1, Ordering::Relaxed);
            run.fail_and_dump(format!(
                "system-eject devid={device_id} drive={drive}: {error}"
            ));
            return;
        }
        /* 系统移除后本地 runtime 还要收尾：AkRemoveDisk 拿到 NOT_FOUND 也算
           “已移除”，BackendRust 会释放 media。 */
        if remove_with_retry(run, device_id, run.config.disposition, true).is_none() {
            return;
        }
        /* 应用侧已经收尾，但系统 PnP 节点可能还没消失；等它退出再进入下一轮。 */
        if !eject::wait_no_yume_drive(Duration::from_secs(15)) {
            run.counters.errors.fetch_add(1, Ordering::Relaxed);
            run.fail_and_dump(format!(
                "system-eject devid={device_id}: device did not disappear in 15s"
            ));
            return;
        }
        completed = completed.saturating_add(1);
        run.counters
            .rounds_completed
            .fetch_add(1, Ordering::Relaxed);
        run.record_latency(started.elapsed());
        run.note_progress();
    }
}

fn reopen_after_close(run: &TestRun) -> bool {
    let deadline = Instant::now() + Duration::from_secs(10);
    let mut retries = 0u64;
    loop {
        if run.context.open().is_ok() {
            return true;
        }
        run.counters.open_failures.fetch_add(1, Ordering::Relaxed);
        if Instant::now() >= deadline {
            run.counters.errors.fetch_add(1, Ordering::Relaxed);
            run.fail_and_dump("session open did not recover after close".to_string());
            return false;
        }
        backoff(retries);
        retries = retries.saturating_add(1);
    }
}

fn run_create_race(run: &Arc<TestRun>) {
    let threads = run.config.threads;
    let device_id = run.config.device_id.unwrap_or(1);
    let mut round = 0u64;
    while !run.is_stop() && (run.config.rounds == 0 || round < run.config.rounds) {
        let before_created = run.counters.created.load(Ordering::Relaxed);
        let gate = Arc::new(StartGate::new(threads));
        let mut handles = Vec::with_capacity(threads);
        for index in 0..threads {
            let thread_gate = Arc::clone(&gate);
            match spawn_round_thread(run, format!("test-create-race-{index}"), move |run| {
                if !thread_gate.mark_ready_and_wait() {
                    return;
                }
                if run.is_stop() {
                    return;
                }
                create_once(&run, device_id);
            }) {
                Ok(handle) => handles.push(handle),
                Err(error) => {
                    gate.abort();
                    run.fail_and_dump(error);
                    break;
                }
            }
        }
        for handle in handles {
            let _ = handle.join();
        }
        if run.is_stop() {
            break;
        }
        let winners = run
            .counters
            .created
            .load(Ordering::Relaxed)
            .saturating_sub(before_created);
        if winners != 1 {
            run.counters.errors.fetch_add(1, Ordering::Relaxed);
            run.fail_and_dump(format!(
                "create-race round {round}: {winners} winners for devid={device_id} (expected 1)"
            ));
            break;
        }
        if remove_with_retry(run, device_id, StagingDisposition::Adopt, true).is_none() {
            break;
        }
        round = round.saturating_add(1);
        run.counters
            .rounds_completed
            .fetch_add(1, Ordering::Relaxed);
        run.note_progress();
    }
}

fn create_once(run: &TestRun, device_id: u32) {
    let media = match create_media(run.config.size_bytes) {
        Ok(media) => media,
        Err(error) => {
            run.counters.errors.fetch_add(1, Ordering::Relaxed);
            run.fail_and_dump(format!(
                "dense-memory-media size={} failed: {error}",
                run.config.size_bytes
            ));
            return;
        }
    };
    run.counters.create_attempts.fetch_add(1, Ordering::Relaxed);
    match try_create(run, disk_config(run, Some(device_id), None), media) {
        Ok(_device_id) => {
            run.counters.created.fetch_add(1, Ordering::Relaxed);
            run.note_progress();
        }
        Err((error_text, returned)) => {
            drop(returned);
            if is_contended_create(&error_text) {
                run.counters
                    .create_contended
                    .fetch_add(1, Ordering::Relaxed);
                run.note_error(format!("create-contended: {error_text}"));
            } else {
                run.counters.errors.fetch_add(1, Ordering::Relaxed);
                run.fail_and_dump(format!("create devid={device_id} failed: {error_text}"));
            }
        }
    }
}

fn run_remove_race(run: &Arc<TestRun>) {
    let threads = run.config.threads;
    let mut round = 0u64;
    while !run.is_stop() && (run.config.rounds == 0 || round < run.config.rounds) {
        let Some(device_id) = create_with_retry(run, None, None) else {
            return;
        };
        let before_removed = run.counters.removed.load(Ordering::Relaxed);
        let before_none = run.counters.remove_none.load(Ordering::Relaxed);
        let gate = Arc::new(StartGate::new(threads));
        let mut handles = Vec::with_capacity(threads);
        for index in 0..threads {
            let thread_gate = Arc::clone(&gate);
            match spawn_round_thread(run, format!("test-remove-race-{index}"), move |run| {
                if !thread_gate.mark_ready_and_wait() {
                    return;
                }
                if run.is_stop() {
                    return;
                }
                let _ = remove_with_retry(&run, device_id, StagingDisposition::Adopt, true);
            }) {
                Ok(handle) => handles.push(handle),
                Err(error) => {
                    gate.abort();
                    run.fail_and_dump(error);
                    break;
                }
            }
        }
        for handle in handles {
            let _ = handle.join();
        }
        if run.is_stop() {
            break;
        }
        let removed = run
            .counters
            .removed
            .load(Ordering::Relaxed)
            .saturating_sub(before_removed);
        let already_gone = run
            .counters
            .remove_none
            .load(Ordering::Relaxed)
            .saturating_sub(before_none);
        if removed != 1 || removed + already_gone != threads as u64 {
            run.counters.errors.fetch_add(1, Ordering::Relaxed);
            run.fail_and_dump(format!(
                "remove-race round {round}: removed={removed} already_gone={already_gone} threads={threads} (expected 1 Ok(Some) and {} Ok(None))",
                threads.saturating_sub(1)
            ));
            break;
        }
        round = round.saturating_add(1);
        run.counters
            .rounds_completed
            .fetch_add(1, Ordering::Relaxed);
        run.note_progress();
    }
}

fn run_close_remove_lifecycle(run: &TestRun) {
    let rounds = run.config.rounds;
    let mut completed = 0u64;
    while !run.is_stop() {
        if rounds != 0 && completed >= rounds {
            run.request_stop();
            return;
        }
        run.context.close();
        if !reopen_after_close(run) {
            return;
        }
        completed = completed.saturating_add(1);
        run.counters
            .rounds_completed
            .fetch_add(1, Ordering::Relaxed);
        run.note_progress();
        thread::sleep(Duration::from_millis(1));
    }
}

fn run_close_remove_worker(run: &TestRun) {
    let mut active_device_id = None;
    while !run.is_stop() {
        let Some(device_id) = create_with_retry(run, None, None) else {
            break;
        };
        active_device_id = Some(device_id);
        if remove_with_retry(run, device_id, StagingDisposition::Adopt, true).is_some() {
            active_device_id = None;
        }
    }
    if let Some(device_id) = active_device_id {
        remove_once_best_effort(run, device_id, StagingDisposition::Adopt);
    }
}

fn run_hold(run: &TestRun) {
    let prefix = run.config.name_prefix.clone();
    let disks = run.config.disks;
    for index in 0..disks {
        if run.is_stop() {
            break;
        }
        let friendly_name = format!("{prefix}-{index}");
        let Some(device_id) = create_with_retry(run, None, Some(&friendly_name)) else {
            break;
        };
        if let Some(slot) = run.hold_entries.get(index) {
            let _ = slot.set(HoldEntry {
                index,
                device_id,
                friendly_name,
                removed: AtomicBool::new(false),
            });
        }
        run.note_progress();
    }
    if !run.is_stop() {
        while !run.is_stop() {
            thread::sleep(WATCHDOG_INTERVAL);
            run.note_progress();
        }
    }
    if run.has_fatal() {
        /* Keep the scene for the fatal dump; the shell shutdown still closes
        the backend after diagnostics finish. */
        return;
    }
    for entry in run.hold_entries.iter().filter_map(OnceLock::get) {
        if entry.removed.load(Ordering::Acquire) {
            continue;
        }
        let _ = remove_with_retry(run, entry.device_id, StagingDisposition::Adopt, false);
        entry.removed.store(true, Ordering::Release);
    }
}

fn print_start(run: &TestRun) {
    println!(
        "test_start kind={} threads={} rounds={} size_bytes={} disposition={} devid={} disks={} name_prefix={:?} stall_ms={} abort_on_stall={}",
        run.config.kind.command_name(),
        run.config.threads,
        run.config.rounds,
        run.config.size_bytes,
        run.config.disposition.text(),
        device_id_text(run.config.device_id),
        run.config.disks,
        run.config.name_prefix,
        run.config.stall_ms,
        run.config.abort_on_stall
    );
}

fn device_id_text(device_id: Option<u32>) -> String {
    device_id
        .map(|device_id| device_id.to_string())
        .unwrap_or_else(|| "auto".to_string())
}

fn print_status(run: &TestRun) {
    let kind = run.config.kind;
    let state = if run.is_stop() {
        "stopping"
    } else if run.threads_alive() == 0 {
        "finished"
    } else {
        "running"
    };
    println!(
        "test_status kind={} state={} threads={} alive={} rounds={} rounds_completed={} delay_ms={} size_bytes={} disposition={} devid={} stall_ms={} abort_on_stall={}",
        kind.command_name(),
        state,
        run.config.threads,
        run.threads_alive(),
        run.config.rounds,
        run.counters.rounds_completed.load(Ordering::Relaxed),
        run.config.delay_ms,
        run.config.size_bytes,
        run.config.disposition.text(),
        device_id_text(run.config.device_id),
        run.config.stall_ms,
        run.config.abort_on_stall
    );
    println!(
        "test_counters create_attempts={} created={} create_retries={} create_contended={} remove_attempts={} removed={} remove_none={} remove_retries={} errors={} open_failures={}",
        run.counters.create_attempts.load(Ordering::Relaxed),
        run.counters.created.load(Ordering::Relaxed),
        run.counters.create_retries.load(Ordering::Relaxed),
        run.counters.create_contended.load(Ordering::Relaxed),
        run.counters.remove_attempts.load(Ordering::Relaxed),
        run.counters.removed.load(Ordering::Relaxed),
        run.counters.remove_none.load(Ordering::Relaxed),
        run.counters.remove_retries.load(Ordering::Relaxed),
        run.counters.errors.load(Ordering::Relaxed),
        run.counters.open_failures.load(Ordering::Relaxed)
    );
    println!(
        "test_latency last_us={} max_us={} elapsed_ms={}",
        run.last_latency_us.load(Ordering::Relaxed),
        run.max_latency_us.load(Ordering::Relaxed),
        run.elapsed_millis()
    );
    println!(
        "test_progress age_ms={} last_progress_ms={} stalled={} stall_reported={}",
        run.progress_age_ms(),
        run.last_progress_ms.load(Ordering::Relaxed),
        run.is_stalled(),
        run.stall_reported.load(Ordering::Relaxed)
    );
    {
        let errors = run
            .errors
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        println!(
            "test_error last={:?} fatal={:?}",
            errors.last.as_deref(),
            errors.fatal.as_deref()
        );
    }

    let disks = run.context.snapshot_disks();
    println!("test_backend_disks count={}", disks.len());
    let mut lifecycle = BTreeMap::<&str, usize>::new();
    for disk in &disks {
        *lifecycle.entry(disk.lifecycle_text.as_str()).or_insert(0) += 1;
    }
    if lifecycle.is_empty() {
        println!("test_lifecycle state=none");
    } else {
        let distribution = lifecycle
            .iter()
            .map(|(lifecycle, count)| format!("{lifecycle}={count}"))
            .collect::<Vec<_>>()
            .join(",");
        println!("test_lifecycle {distribution}");
    }
    for disk in &disks {
        println!(
            "test_disk devid={} disk_bytes={} sector_size={} read_only={} lifecycle={} online={} pending_write_fragments={} cache_busy={}",
            disk.device_id,
            disk.disk_size_bytes,
            disk.sector_size,
            disk.read_only,
            disk.lifecycle_text,
            disk.online,
            disk.pending_write_fragments,
            disk.cache_busy
        );
    }

    match run.context.diagnostic_snapshot() {
        Some(snapshot) => println!(
            "test_backend_queues event_depth={} event_capacity={} event_available={} disk_map_available={} disk_map_count={} session_available={} session_open={} broken={} closing={} pending_write_fragments={} responses_observed={}",
            snapshot.event_queue_depth,
            snapshot.event_queue_capacity,
            snapshot.event_queue_available,
            snapshot.disk_map_available,
            snapshot.disk_count,
            snapshot.session_available,
            snapshot.session_open,
            snapshot.broken,
            snapshot.closing,
            snapshot.pending_write_fragments_total,
            snapshot.responses_observed
        ),
        None => println!("test_backend_queues state=unavailable"),
    }
    match run.context.worst_disk_wait_state() {
        Some(wait) => println!(
            "test_worst_wait devid={} stage={} generation={} elapsed_ms={} host_callbacks_active={} workers_total={} workers_remaining={}",
            wait.client_token,
            wait.stage,
            wait.generation,
            wait.stage_elapsed_ms,
            wait.host_callbacks_active,
            wait.workers_total,
            wait.workers_remaining
        ),
        None => println!("test_worst_wait state=none"),
    }

    for entry in run.hold_entries.iter().filter_map(OnceLock::get) {
        println!(
            "test_hold index={} devid={} friendly={:?} removed={}",
            entry.index,
            entry.device_id,
            entry.friendly_name,
            entry.removed.load(Ordering::Acquire)
        );
    }

    for line in crate::diagnostics::summary() {
        println!("test_diag {line}");
    }
}

fn print_fatal_backend(run: &TestRun) {
    let debug_snapshot = run.context.snapshot();
    let debug_ok = debug_snapshot.is_some();
    let error_text = if debug_ok {
        None
    } else {
        Some("session-not-open".to_string())
    };
    println!(
        "test_fatal_debug_snapshot ok={} error={:?} disk_count={}",
        debug_ok,
        error_text,
        debug_snapshot
            .as_ref()
            .map(|snapshot| snapshot.disks.len())
            .unwrap_or(0)
    );
    if let Some(debug_snapshot) = debug_snapshot {
        println!("test_fatal_session {}", debug_snapshot.session_state_text);
        for disk in &debug_snapshot.disks {
            println!(
                "test_fatal_debug_disk devid={} lifecycle={} online={} disk_bytes={}",
                disk.device_id, disk.lifecycle_text, disk.online, disk.disk_size_bytes
            );
        }
    }
    let log_lines = run.context.log_lines();
    let start = log_lines.len().saturating_sub(FATAL_LOG_LINES);
    for line in &log_lines[start..] {
        println!("test_fatal_backend_log {line}");
    }
}
