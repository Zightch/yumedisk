use std::path::Path;
use std::process::Command;
use std::process::Stdio;
use std::sync::Mutex;

/// 这些测试都会启动真实 rust-cli_tests 或持有真实 driver 命名锁，必须串行，
/// 避免 Rust 默认并行测试相互制造 driver-lock-busy。
static DRIVER_LOCK_SERIAL: Mutex<()> = Mutex::new(());

fn lock_driver_serial() -> std::sync::MutexGuard<'static, ()> {
    DRIVER_LOCK_SERIAL
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner)
}

#[test]
fn three_binaries_have_exact_names_and_expected_startup_boundaries() {
    let _serial = lock_driver_serial();
    let generic = env!("CARGO_BIN_EXE_rust-cli_generic");
    let tests = env!("CARGO_BIN_EXE_rust-cli_tests");
    let net_only = env!("CARGO_BIN_EXE_rust-cli_net-only");

    #[cfg(windows)]
    {
        assert_eq!(
            Path::new(generic)
                .file_name()
                .and_then(|name| name.to_str()),
            Some("rust-cli_generic.exe")
        );
        assert_eq!(
            Path::new(tests).file_name().and_then(|name| name.to_str()),
            Some("rust-cli_tests.exe")
        );
        assert_eq!(
            Path::new(net_only)
                .file_name()
                .and_then(|name| name.to_str()),
            Some("rust-cli_net-only.exe")
        );
    }

    /* generic 在拿到锁之前就拒绝非 yumedisk:// 启动参数。 */
    let output = Command::new(generic)
        .arg("not-a-protocol-argument")
        .output()
        .expect("generic should start");
    assert!(!output.status.success());
    assert!(
        String::from_utf8_lossy(&output.stderr)
            .contains("only accepts a single yumedisk:// startup argument")
    );

    /* net-only 只校验启动参数，不依赖驱动锁或 BackendRust 会话。 */
    let output = Command::new(net_only)
        .output()
        .expect("net-only should start");
    assert!(!output.status.success());
    assert!(
        String::from_utf8_lossy(&output.stderr)
            .contains("usage: rust-cli_net-only <server_url> <claim_code>")
    );

    /* tests 启动获取驱动锁但不打开 BackendRust 会话；EOF 立即正常退出。 */
    let output = Command::new(tests)
        .stdin(Stdio::null())
        .output()
        .expect("tests binary should start");
    assert!(
        output.status.success(),
        "tests binary failed: {}",
        String::from_utf8_lossy(&output.stderr)
    );
    let stdout = String::from_utf8_lossy(&output.stdout);
    assert!(stdout.contains("state=ready(rust-cli_tests)"));
    assert!(stdout.contains("test commands:"));
    assert!(!stdout.contains("backend-session-open-failed"));
}

#[cfg(target_os = "windows")]
#[test]
fn tests_binary_reports_driver_busy_when_driver_lock_is_held() {
    use std::ffi::OsStr;
    use std::iter;
    use std::os::windows::ffi::OsStrExt;
    use std::ptr;

    use windows_sys::Win32::Foundation::CloseHandle;
    use windows_sys::Win32::Security::SECURITY_ATTRIBUTES;
    use windows_sys::Win32::System::Threading::CreateMutexW;

    let _serial = lock_driver_serial();
    let tests = env!("CARGO_BIN_EXE_rust-cli_tests");
    let net_only = env!("CARGO_BIN_EXE_rust-cli_net-only");
    let name: Vec<u16> = OsStr::new("Local\\YumeDisk.RustCli.Driver")
        .encode_wide()
        .chain(iter::once(0))
        .collect();
    let handle = unsafe { CreateMutexW(ptr::null::<SECURITY_ATTRIBUTES>(), 0, name.as_ptr()) };
    assert!(!handle.is_null(), "test mutex should be created");

    let output = Command::new(tests)
        .stdin(Stdio::null())
        .output()
        .expect("tests binary should start");
    assert!(!output.status.success());
    let stderr = String::from_utf8_lossy(&output.stderr);
    assert!(
        stderr.contains("driver-lock-busy"),
        "unexpected stderr: {stderr}"
    );
    assert!(stderr.contains("driver"), "must report driver occupancy");

    /* net-only 不获取 driver 锁：driver lock 被占用时仍只报 usage。 */
    let output = Command::new(net_only)
        .output()
        .expect("net-only should start while driver lock is held");
    assert!(!output.status.success());
    let stderr = String::from_utf8_lossy(&output.stderr);
    assert!(
        stderr.contains("usage: rust-cli_net-only <server_url> <claim_code>"),
        "unexpected stderr: {stderr}"
    );
    assert!(
        !stderr.contains("driver-lock-busy"),
        "net-only must not acquire the driver lock: {stderr}"
    );
    unsafe {
        CloseHandle(handle);
    }

    /* 锁释放后 tests 可以正常启动。 */
    let output = Command::new(tests)
        .stdin(Stdio::null())
        .output()
        .expect("tests binary should start after lock release");
    assert!(output.status.success());
}
