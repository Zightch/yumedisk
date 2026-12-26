mod args;
mod protocol;
use host_runtime::activation as single_instance;
const SINGLE_INSTANCE_MUTEX_NAME: &str = "Local\\YumeDisk.RustCli.Singleton";
const ACTIVATION_PIPE_NAME: &str = r"\\.\pipe\YumeDisk.RustCli.ProtocolActivation";

use std::ffi::OsString;
use std::io::Write;

use args::StartupArgs;
use single_instance::InstanceAction;

use crate::backend::CliHost;
use crate::driver_lock::DriverLock;

pub(super) enum Prepared {
    /// 已有主实例（或无 URI 的重复启动）：转发/退出后结束。
    Forwarded,
    Primary {
        primary: single_instance::PrimaryInstance,
        _driver_lock: DriverLock,
        startup_args: StartupArgs,
    },
}

pub fn run_from_env<I>(args: I) -> Result<(), String>
where
    I: IntoIterator<Item = OsString>,
{
    let startup_args = args::parse_from_env(args)?;
    match prepare(startup_args)? {
        Prepared::Forwarded => Ok(()),
        Prepared::Primary {
            primary,
            _driver_lock,
            startup_args,
        } => run_primary_instance(primary, _driver_lock, startup_args),
    }
}

fn prepare(startup_args: StartupArgs) -> Result<Prepared, String> {
    let action = single_instance::acquire_or_forward_named(
        startup_args.protocol_uri(),
        SINGLE_INSTANCE_MUTEX_NAME,
        ACTIVATION_PIPE_NAME,
        std::time::Duration::from_secs(5),
    )?;
    finish_prepare(action, startup_args, DriverLock::acquire)
}

fn finish_prepare(
    action: InstanceAction,
    startup_args: StartupArgs,
    acquire_driver_lock: impl FnOnce() -> Result<DriverLock, String>,
) -> Result<Prepared, String> {
    match action {
        InstanceAction::Exit => Ok(Prepared::Forwarded),
        InstanceAction::Unavailable(error) => {
            Err(format!("single-instance-mutex-create-failed: {error}"))
        }
        InstanceAction::Primary(primary) => {
            /* 单实例协议转发和驱动锁是两件事：即使本次带了 yumedisk:// URI，
            驱动锁被 tests 占用也必须明确失败，不能当成转发成功。 */
            match acquire_driver_lock() {
                Ok(driver_lock) => Ok(Prepared::Primary {
                    primary,
                    _driver_lock: driver_lock,
                    startup_args,
                }),
                Err(error) => {
                    drop(primary);
                    Err(error)
                }
            }
        }
    }
}

fn run_primary_instance(
    primary: single_instance::PrimaryInstance,
    _driver_lock: DriverLock,
    startup_args: StartupArgs,
) -> Result<(), String> {
    /* 顺序与原实现一致：先启动协议监听、install diagnostics，再打开
    BackendRust/AppKernel 会话，保证 snapshot provider 注册发生在
    diagnostics install 之后。打开失败直接报错退出，不进入 shell，
    也不处理协议 URI。 */
    let listener = primary.start_activation_listener(handle_protocol_activation)?;
    if let Err(error) = crate::diagnostics::install() {
        drop(listener);
        return Err(error);
    }
    let host = match CliHost::open() {
        Ok(host) => host,
        Err(error) => {
            drop(listener);
            return Err(match crate::diagnostics::shutdown() {
                Ok(()) => error,
                Err(diagnostics_error) => {
                    format!("{error}; diagnostics shutdown also failed: {diagnostics_error}")
                }
            });
        }
    };
    if let Some(protocol_uri) = startup_args.protocol_uri() {
        handle_protocol_activation(protocol_uri.to_string());
    }
    let shell_result = super::shell::run_shell(host);
    drop(listener);
    shell_result
}

fn handle_protocol_activation(protocol_uri: String) {
    match protocol::resolve_entry_preview(&protocol_uri) {
        Ok(preview) => {
            println!(
                "protocol_entry_ok display_name=\"{}\" server_url=\"{}\" claim_code=\"{}\" consume_url=\"{}\"",
                escape_log_value(&preview.display_name),
                escape_log_value(&preview.server_url),
                escape_log_value(&preview.claim_code),
                escape_log_value(&preview.consume_url)
            );
        }
        Err(error) => {
            println!(
                "protocol_entry_error reason=\"{}\" status={} entry=\"{}\"",
                error.reason(),
                error.status_code().unwrap_or_default(),
                escape_log_value(error.entry_url().unwrap_or("-"))
            );
        }
    }
    let _ = std::io::stdout().flush();
}

fn escape_log_value(value: &str) -> String {
    let mut escaped = String::with_capacity(value.len());
    for ch in value.chars() {
        match ch {
            '\\' => escaped.push_str("\\\\"),
            '"' => escaped.push_str("\\\""),
            '\n' => escaped.push_str("\\n"),
            '\r' => escaped.push_str("\\r"),
            '\t' => escaped.push_str("\\t"),
            other => escaped.push(other),
        }
    }
    escaped
}

#[cfg(test)]
mod tests {
    use std::sync::atomic::AtomicU64;
    use std::sync::atomic::Ordering;
    use std::time::Duration;

    use super::Prepared;
    use super::args::parse_from_env;
    use super::finish_prepare;
    use super::single_instance;
    use crate::driver_lock::DriverLock;

    fn unique_name(tag: &str) -> String {
        static NEXT: AtomicU64 = AtomicU64::new(0);
        format!(
            "Local\\YumeDisk.RustCli.StartupTest-{}-{tag}-{}",
            std::process::id(),
            NEXT.fetch_add(1, Ordering::Relaxed)
        )
    }

    #[test]
    fn generic_startup_reports_driver_busy_even_with_protocol_uri() {
        let protocol_mutex = unique_name("mutex");
        let protocol_pipe = unique_name("pipe");
        let driver_name = unique_name("driver");
        let _held = DriverLock::acquire_named(&driver_name).expect("hold driver lock");

        let startup_args = parse_from_env(vec![
            std::ffi::OsString::from("rust-cli_generic"),
            std::ffi::OsString::from(
                "yumedisk://import-network-disk?entry=http%3A%2F%2F127.0.0.1%3A1%2Fentry",
            ),
        ])
        .expect("parse startup args");
        let action = single_instance::acquire_or_forward_named(
            startup_args.protocol_uri(),
            &protocol_mutex,
            &protocol_pipe,
            Duration::from_millis(100),
        )
        .expect("primary should acquire protocol singleton");
        let error = match finish_prepare(action, startup_args, || {
            DriverLock::acquire_named(&driver_name)
        }) {
            Ok(_) => panic!("driver lock must reject generic startup"),
            Err(error) => error,
        };
        assert!(
            error.starts_with("driver-lock-busy:"),
            "unexpected error: {error}"
        );
        assert!(
            error.contains("driver"),
            "error must clearly report driver occupancy"
        );

        /* 失败路径已经释放协议单实例锁，可重新成为 primary。 */
        let again = single_instance::acquire_or_forward_named(
            None,
            &protocol_mutex,
            &protocol_pipe,
            Duration::from_millis(100),
        )
        .expect("protocol singleton should be released");
        assert!(matches!(again, single_instance::InstanceAction::Primary(_)));
    }

    #[test]
    fn generic_startup_succeeds_when_both_locks_are_free() {
        let protocol_mutex = unique_name("mutex");
        let protocol_pipe = unique_name("pipe");
        let driver_name = unique_name("driver");
        let startup_args = parse_from_env(vec![std::ffi::OsString::from("rust-cli_generic")])
            .expect("parse startup args");
        let action = single_instance::acquire_or_forward_named(
            None,
            &protocol_mutex,
            &protocol_pipe,
            Duration::from_millis(100),
        )
        .expect("primary should acquire protocol singleton");
        let prepared = finish_prepare(action, startup_args, || {
            DriverLock::acquire_named(&driver_name)
        })
        .expect("generic startup should succeed");
        assert!(matches!(prepared, Prepared::Primary { .. }));
        let busy = DriverLock::acquire_named(&driver_name)
            .err()
            .expect("driver lock is held by the prepared primary");
        assert!(busy.starts_with("driver-lock-busy:"));
        drop(prepared);
    }

    #[test]
    fn tests_driver_lock_conflicts_with_generic_driver_lock() {
        let driver_name = unique_name("driver");
        let generic_lock = DriverLock::acquire_named(&driver_name).expect("generic holds lock");
        let error = DriverLock::acquire_named(&driver_name)
            .err()
            .expect("tests must see driver busy");
        assert!(error.starts_with("driver-lock-busy:"));
        drop(generic_lock);
        let _tests_lock = DriverLock::acquire_named(&driver_name).expect("lock released");
    }
}
