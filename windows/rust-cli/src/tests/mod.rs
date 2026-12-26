//! `rust-cli_tests` entry: top-level stress-test commands.
//!
//! Startup acquires the shared driver lock but does not open the BackendRust
//! session. The session is opened lazily only when a test command actually
//! runs. Finishing a test or `stop` keeps the session alive so `status` can
//! still inspect it; the next test command synchronously closes the old
//! session before opening a fresh one, and process exit closes the session.

use std::ffi::OsString;
use std::io;
use std::io::Write;
use std::sync::Arc;

use crate::backend::AppResult;
use crate::backend::SessionSlot;
use crate::backend::tokenize_command_line;
use crate::driver_lock::DriverLock;

mod engine;

use self::engine::TestCommand;
use self::engine::TestConfig;
use self::engine::TestManager;
use self::engine::list_lines;
use self::engine::parse_test_command;
use self::engine::print_tests_help;

type SessionOpener = fn(&SessionSlot) -> AppResult<()>;

#[derive(Debug)]
enum LoopControl {
    Continue,
    Exit,
}

pub fn run_from_env<I>(args: I) -> Result<(), String>
where
    I: IntoIterator<Item = OsString>,
{
    let _ = args;
    /* tests 与 generic 共用驱动命名锁，但不参与协议单实例，也不打开会话。 */
    let _driver_lock = DriverLock::acquire()?;
    crate::diagnostics::install()?;
    let context = Arc::new(SessionSlot::new());
    /* 与 generic 的 CliHost 注册同一套 backend snapshot provider 和
    AppKernel budget probe；网络挂载快照使用空/默认语义。注册必须在
    diagnostics::install 之后创建，并活到 diagnostics shutdown 之后。 */
    let diagnostic_registrations = crate::backend::register_backend_diagnostics(&context, || {
        Some(crate::diagnostics::NetworkMountDiagnosticSnapshot::default())
    });

    let mut shell = TestsShell::new(context);
    println!("state=ready(rust-cli_tests)");
    print_tests_help();

    let loop_result = shell.run_loop();
    /* 退出顺序固定：先 stop 测试线程，再关闭会话，最后关闭诊断。 */
    shell.stop_tests();
    shell.close_session();
    let diagnostics_result = crate::diagnostics::shutdown();
    drop(diagnostic_registrations);
    combine_shutdown_results(loop_result, diagnostics_result)
}

fn combine_shutdown_results(
    shell_result: AppResult<()>,
    diagnostics_result: Result<(), String>,
) -> AppResult<()> {
    match (shell_result, diagnostics_result) {
        (Ok(()), Ok(())) => Ok(()),
        (Err(error), Ok(())) => Err(error),
        (Ok(()), Err(error)) => Err(error),
        (Err(shell_error), Err(diagnostics_error)) => Err(format!(
            "{shell_error}; diagnostics shutdown also failed: {diagnostics_error}"
        )),
    }
}

struct TestsShell {
    context: Arc<SessionSlot>,
    tests: TestManager,
    opener: SessionOpener,
}

impl TestsShell {
    fn new(context: Arc<SessionSlot>) -> Self {
        Self::with_opener(context, open_backend_session)
    }

    fn with_opener(context: Arc<SessionSlot>, opener: SessionOpener) -> Self {
        Self {
            context,
            tests: TestManager::new(),
            opener,
        }
    }

    fn run_loop(&mut self) -> AppResult<()> {
        let stdin = io::stdin();

        loop {
            print!("> ");
            io::stdout()
                .flush()
                .map_err(|error| format!("stdout-flush-failed: {}", error))?;

            let mut line = String::new();
            let read = stdin
                .read_line(&mut line)
                .map_err(|error| format!("stdin-read-failed: {}", error))?;
            if read == 0 {
                println!("state=eof");
                return Ok(());
            }

            let tokens = match tokenize_command_line(&line) {
                Ok(tokens) => tokens,
                Err(error) => {
                    eprintln!("error: {}", error);
                    continue;
                }
            };
            if tokens.is_empty() {
                continue;
            }
            let token_refs = tokens.iter().map(String::as_str).collect::<Vec<_>>();
            match self.execute(token_refs[0], &token_refs[1..]) {
                Ok(LoopControl::Continue) => {}
                Ok(LoopControl::Exit) => return Ok(()),
                Err(error) => eprintln!("error: {}", error),
            }
        }
    }

    fn execute(&mut self, command: &str, args: &[&str]) -> AppResult<LoopControl> {
        if command.eq_ignore_ascii_case("help") {
            print_tests_help();
            return Ok(LoopControl::Continue);
        }
        if command.eq_ignore_ascii_case("exit") || command.eq_ignore_ascii_case("quit") {
            return Ok(LoopControl::Exit);
        }

        let mut full = Vec::with_capacity(args.len() + 1);
        full.push(command);
        full.extend_from_slice(args);
        match parse_test_command(&full)? {
            TestCommand::Run(config) => self.start_test(config)?,
            TestCommand::Stop => self.tests.stop()?,
            TestCommand::Status => self.tests.status()?,
            TestCommand::List => {
                for line in list_lines() {
                    println!("{line}");
                }
            }
        }
        Ok(LoopControl::Continue)
    }

    fn start_test(&mut self, config: TestConfig) -> AppResult<()> {
        /* 先确认没有正在运行的测试，再关闭旧会话：不能在旧 worker 还
        持有会话时关掉它，也不能让新测试复用上一轮可能残留的会话。 */
        if let Some(kind) = self.tests.running_test_name() {
            return Err(format!("test already running: {kind} (use stop first)"));
        }
        let disks = self.context.snapshot_disks();
        if config.requires_empty_backend() && !disks.is_empty() {
            return Err(format!(
                "{} requires an empty backend; remove the managed disk(s) first",
                config.kind.command_name()
            ));
        }
        if let Some(device_id) = config.requires_free_device_id()
            && disks.iter().any(|disk| disk.device_id == device_id)
        {
            return Err(format!(
                "{} requires devid {} to be free; it is already in use",
                config.kind.command_name(),
                device_id
            ));
        }
        /* 上一轮测试已结束且无运行中的测试：同步关闭旧会话，再按需打开
        一份干净会话。进程退出路径仍单独关闭会话。 */
        self.context.close();
        (self.opener)(&self.context)
            .map_err(|error| format!("backend-session-open-failed: {error}"))?;
        self.tests.start(config, Arc::clone(&self.context))
    }

    fn stop_tests(&mut self) {
        self.tests.shutdown();
    }

    fn close_session(&mut self) {
        self.context.close();
    }
}

fn open_backend_session(context: &SessionSlot) -> AppResult<()> {
    context.open().map_err(|error| error.to_string())
}

#[cfg(test)]
mod entry_tests {
    use std::sync::Arc;
    use std::sync::atomic::AtomicUsize;
    use std::sync::atomic::Ordering;
    use std::thread;
    use std::time::Duration;
    use std::time::Instant;

    use super::TestsShell;
    use crate::backend::SessionSlot;

    static CONTROL_OPEN_CALLS: AtomicUsize = AtomicUsize::new(0);
    static LAZY_OPEN_CALLS: AtomicUsize = AtomicUsize::new(0);
    static REMOVED_OPEN_CALLS: AtomicUsize = AtomicUsize::new(0);
    static LIFECYCLE_OPEN_CALLS: AtomicUsize = AtomicUsize::new(0);
    static RUNNING_OPEN_CALLS: AtomicUsize = AtomicUsize::new(0);

    fn fail_open_control(_: &SessionSlot) -> Result<(), String> {
        CONTROL_OPEN_CALLS.fetch_add(1, Ordering::Relaxed);
        Err("injected-open-failure".to_string())
    }

    fn fail_open_lazy(_: &SessionSlot) -> Result<(), String> {
        LAZY_OPEN_CALLS.fetch_add(1, Ordering::Relaxed);
        Err("injected-open-failure".to_string())
    }

    fn fail_open_removed(_: &SessionSlot) -> Result<(), String> {
        REMOVED_OPEN_CALLS.fetch_add(1, Ordering::Relaxed);
        Err("injected-open-failure".to_string())
    }

    fn fail_open_running(_: &SessionSlot) -> Result<(), String> {
        RUNNING_OPEN_CALLS.fetch_add(1, Ordering::Relaxed);
        Err("injected-open-failure".to_string())
    }

    fn noop_open(_: &SessionSlot) -> Result<(), String> {
        LIFECYCLE_OPEN_CALLS.fetch_add(1, Ordering::Relaxed);
        Ok(())
    }

    fn wait_for_no_running_test(shell: &TestsShell) {
        let deadline = Instant::now() + Duration::from_secs(3);
        while shell.tests.running_test_name().is_some() {
            assert!(Instant::now() < deadline, "test did not finish in time");
            thread::sleep(Duration::from_millis(5));
        }
    }

    #[test]
    fn tests_shell_does_not_open_session_at_startup_or_for_control_commands() {
        CONTROL_OPEN_CALLS.store(0, Ordering::Relaxed);
        let context = Arc::new(SessionSlot::new());
        let mut shell = TestsShell::with_opener(Arc::clone(&context), fail_open_control);
        assert_eq!(shell.context.session_state_text(), "lifecycle=closed");

        shell.execute("status", &[]).expect("status should work");
        shell.execute("stop", &[]).expect("stop should work");
        shell.execute("list", &[]).expect("list should work");
        shell.execute("help", &[]).expect("help should work");
        assert_eq!(CONTROL_OPEN_CALLS.load(Ordering::Relaxed), 0);
        assert!(!context.is_open());
        assert_eq!(context.close_calls(), 0);
    }

    #[test]
    fn tests_shell_opens_session_lazily_when_a_test_command_runs() {
        LAZY_OPEN_CALLS.store(0, Ordering::Relaxed);
        let context = Arc::new(SessionSlot::new());
        let mut shell = TestsShell::with_opener(Arc::clone(&context), fail_open_lazy);

        let error = shell
            .execute("normal-200", &["rounds=1"])
            .expect_err("injected opener must fail the test command");
        assert!(
            error.contains("backend-session-open-failed"),
            "error: {error}"
        );
        assert_eq!(LAZY_OPEN_CALLS.load(Ordering::Relaxed), 1);
        assert_eq!(
            context.close_calls(),
            1,
            "old session is closed before opening the next test session"
        );
        assert!(!context.is_open());
    }

    #[test]
    fn removed_placeholder_test_commands_are_rejected() {
        let context = Arc::new(SessionSlot::new());
        let mut shell = TestsShell::with_opener(context, fail_open_removed);
        for command in ["pause-renegotiate", "network-reconnect", "test"] {
            let error = shell
                .execute(command, &[])
                .expect_err("removed command must be rejected");
            assert!(
                error.contains("unknown test command"),
                "unexpected error for {command}: {error}"
            );
        }
        assert_eq!(REMOVED_OPEN_CALLS.load(Ordering::Relaxed), 0);
    }

    #[test]
    fn finished_test_keeps_session_for_status_and_next_test_reopens_it_synchronously() {
        LIFECYCLE_OPEN_CALLS.store(0, Ordering::Relaxed);
        let context = Arc::new(SessionSlot::new());
        let mut shell = TestsShell::with_opener(Arc::clone(&context), noop_open);

        shell
            .execute("normal-200", &["rounds=1"])
            .expect("test command should start");
        wait_for_no_running_test(&shell);
        /* 测试自然结束后不关闭会话，status 仍可读取 backend snapshot。
        开始第一条测试命令时已同步关闭过一次旧会话。 */
        assert_eq!(LIFECYCLE_OPEN_CALLS.load(Ordering::Relaxed), 1);
        assert_eq!(
            context.close_calls(),
            1,
            "finishing a test must not close its session"
        );
        shell.execute("status", &[]).expect("status should work");
        assert_eq!(context.close_calls(), 1);

        /* stop 也不关闭会话，保留 status 可见性。 */
        shell.execute("stop", &[]).expect("stop should work");
        assert_eq!(context.close_calls(), 1);

        /* 下一次测试开始前同步关闭旧会话，并且旧 guard 不会关闭新会话。 */
        shell
            .execute("normal-200", &["rounds=1"])
            .expect("second test command should start");
        assert_eq!(
            context.close_calls(),
            2,
            "starting a new test must synchronously close the old session"
        );
        wait_for_no_running_test(&shell);
        assert_eq!(
            context.close_calls(),
            2,
            "the finished old worker must not close the new session"
        );
        shell.execute("stop", &[]).expect("stop should work");
        assert_eq!(context.close_calls(), 2);
    }

    #[test]
    fn running_test_is_not_closed_by_a_new_test_command() {
        RUNNING_OPEN_CALLS.store(0, Ordering::Relaxed);
        let context = Arc::new(SessionSlot::new());
        let mut shell = TestsShell::with_opener(Arc::clone(&context), fail_open_running);
        shell.tests.mark_running_for_test();
        let before = context.close_calls();

        let error = shell
            .execute("normal-200", &["rounds=1"])
            .expect_err("a running test must reject a new test command");
        assert!(error.contains("test already running"), "error: {error}");
        assert_eq!(context.close_calls(), before);
        assert_eq!(RUNNING_OPEN_CALLS.load(Ordering::Relaxed), 0);
    }
}
