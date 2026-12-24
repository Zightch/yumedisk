use std::panic::AssertUnwindSafe;
use std::panic::catch_unwind;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::atomic::Ordering;
use std::thread;
use std::thread::JoinHandle;
use std::time::Duration;
use std::time::Instant;

use crate::backend::AppResult;
use crate::backend::SessionSlot;

use super::model::AliveGuard;
use super::model::TestConfig;
use super::model::TestKind;
use super::model::TestRun;
use super::model::WATCHDOG_INTERVAL;
use super::report::print_start;
use super::report::print_status;
use super::runners::run_close_remove_lifecycle;
use super::runners::run_close_remove_worker;
use super::runners::run_concurrency_add_remove;
use super::runners::run_create_race;
use super::runners::run_hold;
use super::runners::run_normal_rounds;
use super::runners::run_remove_race;
use super::runners::run_session_close_rounds;
use super::runners::run_system_eject_rounds;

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
        if let Some(existing) = active.as_ref()
            && (existing.threads_alive() > 0 || !existing.is_finished())
        {
            return Err(format!(
                "test already running: {} (use stop first)",
                existing.config.kind.command_name()
            ));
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
    /// handles are retained so a later `stop` can join them.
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
        let deadline = Instant::now() + super::model::STOP_JOIN_TIMEOUT;
        while run.threads_alive() > 0 && Instant::now() < deadline {
            thread::sleep(Duration::from_millis(10));
        }
        let alive = run.threads_alive();
        if alive > 0 {
            println!(
                "test_stop state=timed_out threads_still_running={alive} timeout_ms={}",
                super::model::STOP_JOIN_TIMEOUT.as_millis()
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

    /// 返回当前仍在运行的测试命令名；已结束的 run 返回 None。
    pub(crate) fn running_test_name(&self) -> Option<&'static str> {
        self.active
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .as_ref()
            .filter(|run| run.threads_alive() > 0 || !run.is_finished())
            .map(|run| run.config.kind.command_name())
    }

    /// 测试专用：注入一个逻辑上仍在运行的 run，用于验证新测试不会关闭
    /// 正在运行的测试会话。
    #[cfg(test)]
    pub(crate) fn mark_running_for_test(&self) {
        let run = Arc::new(TestRun::new(
            TestConfig::defaults(TestKind::Normal200),
            Arc::new(SessionSlot::new()),
            1,
        ));
        *self
            .active
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner) = Some(run);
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
                    super::model::panic_message(payload.as_ref())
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

pub(super) fn spawn_round_thread(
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
                super::model::panic_message(payload.as_ref())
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
