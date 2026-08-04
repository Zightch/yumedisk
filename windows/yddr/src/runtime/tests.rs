use std::fs;
use std::path::Path;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::Barrier;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::thread;
use std::time::Duration;
use std::time::Instant;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use super::DiagnosticFailureStage;
use super::DiagnosticHub;
use super::DiagnosticManagerConfig;
use super::DiagnosticProvider;
use super::DiagnosticProviderState;
use super::DiagnosticSessionHandle;
use super::DiagnosticSessionManager;
use super::DiagnosticState;
use super::ProviderError;
use super::ProviderSession;
use super::SessionControlError;
use crate::read_session;

static NEXT_TEST_ROOT: AtomicU64 = AtomicU64::new(1);

#[test]
fn existing_hub_reference_tracks_dynamic_sessions_and_rejects_old_generation() {
    let root = TestRoot::new("dynamic-hub");
    let hub = Arc::new(DiagnosticHub::new());
    let provider = Arc::new(ProbeProvider::new("probe"));
    let manager = isolated_manager(
        &root,
        vec![provider.clone() as Arc<dyn DiagnosticProvider>],
        Arc::clone(&hub),
        Duration::from_secs(1),
    );

    assert!(hub.try_enter().is_none());
    let first = manager.start().expect("start first session");
    assert_eq!(hub.active_generation(), Some(first.generation));
    let lease = hub.try_enter().expect("enter active session");
    assert_eq!(lease.generation(), first.generation);
    drop(lease);

    let old_handle = provider.latest_handle();
    assert_eq!(
        old_handle
            .try_enter()
            .expect("provider handle enters active session")
            .generation(),
        first.generation
    );
    manager.stop().expect("stop first session");
    assert!(old_handle.try_enter().is_none());
    assert!(hub.try_enter().is_none());

    let second = manager.start().expect("start second session");
    assert!(second.generation > first.generation);
    assert!(hub.try_enter_generation(first.generation).is_none());
    assert_eq!(
        hub.try_enter_generation(second.generation)
            .expect("enter current generation")
            .generation(),
        second.generation
    );
    assert!(old_handle.try_enter().is_none());
    manager.stop().expect("stop second session");
}

#[test]
fn concurrent_start_calls_create_exactly_one_session() {
    let root = TestRoot::new("concurrent-start");
    let hub = Arc::new(DiagnosticHub::new());
    let provider = Arc::new(ProbeProvider::new("probe"));
    let manager = Arc::new(isolated_manager(
        &root,
        vec![provider.clone() as Arc<dyn DiagnosticProvider>],
        hub,
        Duration::from_secs(2),
    ));
    let barrier = Arc::new(Barrier::new(9));
    let mut workers = Vec::new();
    for _ in 0..8 {
        let manager = Arc::clone(&manager);
        let barrier = Arc::clone(&barrier);
        workers.push(thread::spawn(move || {
            barrier.wait();
            manager.start().expect("concurrent start")
        }));
    }
    barrier.wait();

    let sessions: Vec<_> = workers
        .into_iter()
        .map(|worker| worker.join().expect("start worker"))
        .collect();
    assert!(sessions.iter().all(|session| session == &sessions[0]));
    assert_eq!(provider.starts.load(Ordering::Acquire), 1);
    assert_eq!(directory_count(root.path()), 1);
    manager.stop().expect("stop concurrent session");
}

#[test]
fn stop_waits_for_an_in_progress_start_then_closes_the_session() {
    let root = TestRoot::new("start-stop-race");
    let hub = Arc::new(DiagnosticHub::new());
    let provider = Arc::new(BlockingStartProvider::new());
    let manager = Arc::new(isolated_manager(
        &root,
        vec![provider.clone() as Arc<dyn DiagnosticProvider>],
        hub,
        Duration::from_secs(2),
    ));

    let start_manager = Arc::clone(&manager);
    let starter = thread::spawn(move || start_manager.start());
    provider.wait_until_entered();
    let stop_manager = Arc::clone(&manager);
    let stopper = thread::spawn(move || stop_manager.stop());
    provider.release_start();

    starter
        .join()
        .expect("start thread")
        .expect("start session");
    let stopped = stopper.join().expect("stop thread").expect("stop session");
    assert_eq!(stopped.state, DiagnosticState::Stopped);
    assert_eq!(provider.stops.load(Ordering::Acquire), 1);
}

#[test]
fn held_recorder_lease_leaves_session_incomplete_until_retry() {
    let root = TestRoot::new("lease-timeout");
    let hub = Arc::new(DiagnosticHub::new());
    let manager = isolated_manager(
        &root,
        Vec::new(),
        Arc::clone(&hub),
        Duration::from_millis(30),
    );
    let info = manager.start().expect("start session");
    let lease = hub.try_enter().expect("hold active lease");

    let failure = manager.stop().expect_err("lease must delay stop");
    assert_failure_stage(failure, DiagnosticFailureStage::RecorderDrain);
    assert_eq!(manager.status().state, DiagnosticState::Failed);
    assert!(
        !read_session(&info.directory)
            .expect("read incomplete session")
            .complete
    );

    drop(lease);
    let stopped = manager.stop().expect("retry stop after lease release");
    assert_eq!(stopped.state, DiagnosticState::Stopped);
    assert!(
        read_session(&info.directory)
            .expect("read complete session")
            .complete
    );
}

#[test]
fn provider_start_failure_rolls_back_every_invoked_provider() {
    let root = TestRoot::new("start-rollback");
    let hub = Arc::new(DiagnosticHub::new());
    let first = Arc::new(ProbeProvider::new("first"));
    let second = Arc::new(ProbeProvider::new("second"));
    second.fail_starts.store(1, Ordering::Release);
    let manager = isolated_manager(
        &root,
        vec![
            first.clone() as Arc<dyn DiagnosticProvider>,
            second.clone() as Arc<dyn DiagnosticProvider>,
        ],
        Arc::clone(&hub),
        Duration::from_secs(1),
    );

    let failure = manager.start().expect_err("second provider must fail");
    assert_failure_stage(failure, DiagnosticFailureStage::ProviderStart);
    let failed_info = manager.status().session.expect("failed session info");
    assert_eq!(first.starts.load(Ordering::Acquire), 1);
    assert_eq!(second.starts.load(Ordering::Acquire), 1);
    assert_eq!(first.stops.load(Ordering::Acquire), 1);
    assert_eq!(second.stops.load(Ordering::Acquire), 1);
    assert!(hub.try_enter().is_none());
    assert!(
        !read_session(&failed_info.directory)
            .expect("read rolled back session")
            .complete
    );

    let retry = manager.start().expect("retry after complete rollback");
    assert!(retry.generation > failed_info.generation);
    manager.stop().expect("stop retried session");
}

#[test]
fn failed_provider_stop_blocks_new_session_until_cleanup_retry() {
    let root = TestRoot::new("stop-retry");
    let hub = Arc::new(DiagnosticHub::new());
    let provider = Arc::new(ProbeProvider::new("probe"));
    provider.fail_stops.store(1, Ordering::Release);
    let manager = isolated_manager(
        &root,
        vec![provider.clone() as Arc<dyn DiagnosticProvider>],
        hub,
        Duration::from_secs(1),
    );
    let info = manager.start().expect("start session");

    let failure = manager.stop().expect_err("first provider stop must fail");
    assert_failure_stage(failure, DiagnosticFailureStage::ProviderStop);
    assert!(matches!(
        manager.start(),
        Err(SessionControlError::CleanupRequired)
    ));
    assert!(
        !read_session(&info.directory)
            .expect("read incomplete session")
            .complete
    );

    manager.stop().expect("retry provider cleanup");
    assert!(
        read_session(&info.directory)
            .expect("read complete session")
            .complete
    );
    assert_eq!(provider.stops.load(Ordering::Acquire), 2);
}

#[test]
fn shutdown_stops_finishes_and_permanently_disables_the_manager() {
    let root = TestRoot::new("shutdown");
    let hub = Arc::new(DiagnosticHub::new());
    let provider = Arc::new(ProbeProvider::new("probe"));
    let manager = isolated_manager(
        &root,
        vec![provider.clone() as Arc<dyn DiagnosticProvider>],
        hub,
        Duration::from_secs(1),
    );
    let info = manager.start().expect("start session");

    let status = manager.shutdown().expect("shutdown manager");
    assert_eq!(status.state, DiagnosticState::Stopped);
    assert!(status.shutdown_requested);
    assert_eq!(status.providers[0].state, DiagnosticProviderState::Shutdown);
    assert_eq!(provider.stops.load(Ordering::Acquire), 1);
    assert_eq!(provider.shutdowns.load(Ordering::Acquire), 1);
    assert!(
        read_session(&info.directory)
            .expect("read shutdown session")
            .complete
    );
    assert!(matches!(
        manager.start(),
        Err(SessionControlError::ShuttingDown)
    ));
}

#[test]
fn shutdown_can_finalize_after_provider_stop_fails_but_provider_shutdown_succeeds() {
    let root = TestRoot::new("shutdown-stop-recovery");
    let hub = Arc::new(DiagnosticHub::new());
    let provider = Arc::new(ProbeProvider::new("probe"));
    provider.fail_stops.store(1, Ordering::Release);
    let manager = isolated_manager(
        &root,
        vec![provider.clone() as Arc<dyn DiagnosticProvider>],
        hub,
        Duration::from_secs(1),
    );
    let info = manager.start().expect("start session");

    let status = manager.shutdown().expect("shutdown recovers failed stop");
    assert_eq!(status.state, DiagnosticState::Stopped);
    assert_eq!(status.providers[0].state, DiagnosticProviderState::Shutdown);
    assert_eq!(provider.stops.load(Ordering::Acquire), 1);
    assert_eq!(provider.shutdowns.load(Ordering::Acquire), 1);
    assert!(
        read_session(&info.directory)
            .expect("read recovered shutdown session")
            .complete
    );
}

fn isolated_manager(
    root: &TestRoot,
    providers: Vec<Arc<dyn DiagnosticProvider>>,
    hub: Arc<DiagnosticHub>,
    timeout: Duration,
) -> DiagnosticSessionManager {
    DiagnosticSessionManager::isolated(
        DiagnosticManagerConfig::new(root.path(), "runtime-tests").with_lifecycle_timeout(timeout),
        providers,
        hub,
    )
    .expect("build isolated manager")
}

fn assert_failure_stage(error: SessionControlError, expected: DiagnosticFailureStage) {
    match error {
        SessionControlError::Failed(failure) => assert_eq!(failure.stage, expected),
        other => panic!("expected YDDR lifecycle failure, got {other:?}"),
    }
}

struct ProbeProvider {
    name: &'static str,
    starts: AtomicUsize,
    stops: AtomicUsize,
    shutdowns: AtomicUsize,
    fail_starts: AtomicUsize,
    fail_stops: AtomicUsize,
    sessions: Mutex<Vec<ProviderSession>>,
}

impl ProbeProvider {
    fn new(name: &'static str) -> Self {
        Self {
            name,
            starts: AtomicUsize::new(0),
            stops: AtomicUsize::new(0),
            shutdowns: AtomicUsize::new(0),
            fail_starts: AtomicUsize::new(0),
            fail_stops: AtomicUsize::new(0),
            sessions: Mutex::new(Vec::new()),
        }
    }

    fn latest_handle(&self) -> DiagnosticSessionHandle {
        self.sessions
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .last()
            .expect("provider session")
            .handle()
    }
}

impl DiagnosticProvider for ProbeProvider {
    fn name(&self) -> &'static str {
        self.name
    }

    fn start(&self, session: ProviderSession, _deadline: Instant) -> Result<(), ProviderError> {
        self.starts.fetch_add(1, Ordering::AcqRel);
        self.sessions
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .push(session);
        if consume_failure(&self.fail_starts) {
            return Err(ProviderError::new("configured start failure"));
        }
        Ok(())
    }

    fn stop(&self, _deadline: Instant) -> Result<(), ProviderError> {
        self.stops.fetch_add(1, Ordering::AcqRel);
        if consume_failure(&self.fail_stops) {
            return Err(ProviderError::new("configured stop failure"));
        }
        Ok(())
    }

    fn shutdown(&self, _deadline: Instant) -> Result<(), ProviderError> {
        self.shutdowns.fetch_add(1, Ordering::AcqRel);
        Ok(())
    }
}

struct BlockingStartProvider {
    entered: (Mutex<bool>, Condvar),
    released: (Mutex<bool>, Condvar),
    stops: AtomicUsize,
}

impl BlockingStartProvider {
    fn new() -> Self {
        Self {
            entered: (Mutex::new(false), Condvar::new()),
            released: (Mutex::new(false), Condvar::new()),
            stops: AtomicUsize::new(0),
        }
    }

    fn wait_until_entered(&self) {
        let (lock, changed) = &self.entered;
        let mut entered = lock
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        while !*entered {
            entered = changed
                .wait(entered)
                .unwrap_or_else(std::sync::PoisonError::into_inner);
        }
    }

    fn release_start(&self) {
        let (lock, changed) = &self.released;
        *lock
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner) = true;
        changed.notify_all();
    }
}

impl DiagnosticProvider for BlockingStartProvider {
    fn name(&self) -> &'static str {
        "blocking"
    }

    fn start(&self, _session: ProviderSession, deadline: Instant) -> Result<(), ProviderError> {
        let (entered_lock, entered_changed) = &self.entered;
        *entered_lock
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner) = true;
        entered_changed.notify_all();

        let (release_lock, release_changed) = &self.released;
        let mut released = release_lock
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        while !*released {
            let now = Instant::now();
            if now >= deadline {
                return Err(ProviderError::new("start release deadline expired"));
            }
            let (next_released, timeout) = release_changed
                .wait_timeout(released, deadline.saturating_duration_since(now))
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            released = next_released;
            if timeout.timed_out() && !*released {
                return Err(ProviderError::new("start release deadline expired"));
            }
        }
        Ok(())
    }

    fn stop(&self, _deadline: Instant) -> Result<(), ProviderError> {
        self.stops.fetch_add(1, Ordering::AcqRel);
        Ok(())
    }
}

fn consume_failure(counter: &AtomicUsize) -> bool {
    counter
        .fetch_update(Ordering::AcqRel, Ordering::Acquire, |current| {
            current.checked_sub(1)
        })
        .is_ok()
}

fn directory_count(root: &Path) -> usize {
    let entries: Vec<_> = fs::read_dir(root)
        .expect("read test log root")
        .collect::<Result<_, _>>()
        .expect("read test session directories");
    entries.len()
}

struct TestRoot(PathBuf);

impl TestRoot {
    fn new(label: &str) -> Self {
        let sequence = NEXT_TEST_ROOT.fetch_add(1, Ordering::Relaxed);
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .expect("test clock")
            .as_nanos();
        Self(std::env::temp_dir().join(format!(
            "yddr-runtime-{label}-{}-{now}-{sequence}",
            std::process::id()
        )))
    }

    fn path(&self) -> &Path {
        &self.0
    }
}

impl Drop for TestRoot {
    fn drop(&mut self) {
        if let Err(error) = fs::remove_dir_all(&self.0) {
            assert_eq!(
                error.kind(),
                std::io::ErrorKind::NotFound,
                "remove YDDR test root {}: {error}",
                self.0.display()
            );
        }
    }
}
