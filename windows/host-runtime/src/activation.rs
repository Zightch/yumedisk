#[cfg(target_os = "windows")]
mod imp {
    use std::ffi::OsStr;
    use std::iter;
    use std::os::windows::ffi::OsStrExt;
    use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
    use std::ptr;
    use std::sync::Arc;
    use std::thread;
    use std::time::Duration;
    use std::time::Instant;

    use windows_sys::Win32::Foundation::{
        ERROR_ALREADY_EXISTS, ERROR_BROKEN_PIPE, ERROR_IO_PENDING, ERROR_MORE_DATA, ERROR_NO_DATA,
        ERROR_PIPE_CONNECTED, HANDLE, INVALID_HANDLE_VALUE, WAIT_OBJECT_0,
    };
    use windows_sys::Win32::Security::SECURITY_ATTRIBUTES;
    use windows_sys::Win32::Storage::FileSystem::{
        CreateFileW, FILE_ATTRIBUTE_NORMAL, FILE_FLAG_OVERLAPPED, FILE_GENERIC_READ,
        FILE_GENERIC_WRITE, OPEN_EXISTING, PIPE_ACCESS_DUPLEX, ReadFile, WriteFile,
    };
    use windows_sys::Win32::System::IO::{CancelIoEx, GetOverlappedResult, OVERLAPPED};
    use windows_sys::Win32::System::Pipes::{
        ConnectNamedPipe, CreateNamedPipeW, DisconnectNamedPipe, PIPE_READMODE_MESSAGE,
        PIPE_TYPE_MESSAGE, PIPE_UNLIMITED_INSTANCES, PIPE_WAIT,
    };
    use windows_sys::Win32::System::Threading::{
        CreateEventW, CreateMutexW, INFINITE, SetEvent, WaitForMultipleObjects, WaitForSingleObject,
    };

    const PIPE_BUFFER_BYTES: usize = 64 * 1024;
    const PIPE_CONNECT_TIMEOUT: Duration = Duration::from_secs(5);
    const PIPE_RETRY_INTERVAL: Duration = Duration::from_millis(50);

    fn event() -> Result<OwnedHandle, String> {
        let raw = unsafe { CreateEventW(ptr::null(), 1, 0, ptr::null()) };
        if raw.is_null() {
            return Err(std::io::Error::last_os_error().to_string());
        }
        Ok(unsafe { OwnedHandle::from_raw_handle(raw) })
    }

    pub enum InstanceAction {
        Primary(PrimaryInstance),
        Unavailable(std::io::Error),
        Exit,
    }

    pub struct PrimaryInstance {
        _mutex: OwnedHandle,
        pipe_name: String,
    }
    pub struct ActivationListener {
        stop: Arc<OwnedHandle>,
        thread: Option<thread::JoinHandle<()>>,
    }

    impl Drop for ActivationListener {
        fn drop(&mut self) {
            unsafe {
                SetEvent(self.stop.as_raw_handle());
            }
            if let Some(thread) = self.thread.take() {
                let _ = thread.join();
            }
        }
    }

    pub fn acquire_or_forward_named(
        protocol_uri: Option<&str>,
        mutex_name: &str,
        pipe_name: &str,
        connect_timeout: Duration,
    ) -> Result<InstanceAction, String> {
        let mutex_handle = create_mutex(mutex_name);
        if mutex_handle.is_null() {
            return Ok(InstanceAction::Unavailable(std::io::Error::last_os_error()));
        }

        let last_error = std::io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or_default() as u32;
        let mutex = unsafe { OwnedHandle::from_raw_handle(mutex_handle) };
        if last_error == ERROR_ALREADY_EXISTS {
            if let Some(protocol_uri) = protocol_uri {
                forward_protocol_uri(pipe_name, protocol_uri, connect_timeout)?;
            }
            return Ok(InstanceAction::Exit);
        }

        Ok(InstanceAction::Primary(PrimaryInstance {
            _mutex: mutex,
            pipe_name: pipe_name.to_owned(),
        }))
    }

    impl PrimaryInstance {
        pub fn start_activation_listener<F>(&self, handler: F) -> Result<ActivationListener, String>
        where
            F: Fn(String) + Send + 'static,
        {
            let stop = Arc::new(event()?);
            let signal = Arc::clone(&stop);
            let pipe_name = self.pipe_name.clone();
            let thread = thread::Builder::new()
                .name("protocol-listener".into())
                .spawn(move || listen(&pipe_name, &signal, handler))
                .map_err(|e| format!("protocol-listener-spawn-failed: {e}"))?;
            Ok(ActivationListener {
                stop,
                thread: Some(thread),
            })
        }
    }

    // OVERLAPPED 和缓冲区必须活到系统报告完成，包括退出时主动取消的请求。
    fn pipe_io(
        pipe: HANDLE,
        stop: Option<HANDLE>,
        timeout: u32,
        start: impl FnOnce(*mut OVERLAPPED) -> i32,
    ) -> Result<u32, u32> {
        let completion =
            event().map_err(|_| windows_sys::Win32::Foundation::ERROR_NOT_ENOUGH_MEMORY)?;
        let mut op: OVERLAPPED = unsafe { std::mem::zeroed() };
        op.hEvent = completion.as_raw_handle();
        if start(&mut op) == 0 {
            let code = unsafe { windows_sys::Win32::Foundation::GetLastError() };
            if code != ERROR_IO_PENDING {
                return Err(code);
            }
            let completed = if let Some(stop) = stop {
                let handles = [stop, op.hEvent];
                unsafe {
                    WaitForMultipleObjects(2, handles.as_ptr(), 0, timeout) == WAIT_OBJECT_0 + 1
                }
            } else {
                unsafe { WaitForSingleObject(op.hEvent, timeout) == WAIT_OBJECT_0 }
            };
            if !completed {
                let mut ignored = 0;
                unsafe {
                    CancelIoEx(pipe, &op);
                    GetOverlappedResult(pipe, &op, &mut ignored, 1);
                }
                return Err(windows_sys::Win32::Foundation::ERROR_OPERATION_ABORTED);
            }
        }
        let mut count = 0;
        if unsafe { GetOverlappedResult(pipe, &op, &mut count, 1) } == 0 {
            Err(unsafe { windows_sys::Win32::Foundation::GetLastError() })
        } else {
            Ok(count)
        }
    }

    fn listen(name: &str, stop: &OwnedHandle, handler: impl Fn(String)) {
        let stop = stop.as_raw_handle();
        let running = || unsafe { WaitForSingleObject(stop, 0) != WAIT_OBJECT_0 };
        while running() {
            let raw = create_pipe_instance(name);
            if raw == INVALID_HANDLE_VALUE {
                eprintln!(
                    "protocol-pipe-create-failed: {}",
                    std::io::Error::last_os_error()
                );
                return;
            }
            let _pipe = unsafe { OwnedHandle::from_raw_handle(raw) };
            match pipe_io(raw, Some(stop), INFINITE, |op| unsafe {
                ConnectNamedPipe(raw, op)
            }) {
                Ok(_) | Err(ERROR_PIPE_CONNECTED) => {}
                Err(ERROR_NO_DATA) => continue,
                Err(e) => {
                    if running() {
                        eprintln!("protocol-pipe-connect-failed: {e}");
                    }
                    return;
                }
            }
            let mut msg = Vec::new();
            let mut buffer = vec![0u8; PIPE_BUFFER_BYTES];
            while running() {
                match pipe_io(
                    raw,
                    Some(stop),
                    PIPE_CONNECT_TIMEOUT.as_millis() as u32,
                    |op| unsafe {
                        ReadFile(
                            raw,
                            buffer.as_mut_ptr(),
                            buffer.len() as u32,
                            ptr::null_mut(),
                            op,
                        )
                    },
                ) {
                    Ok(n) => {
                        msg.extend_from_slice(&buffer[..n as usize]);
                        if running() && !msg.is_empty() {
                            match String::from_utf8(msg) {
                                Ok(uri) => handler(uri),
                                Err(_) => eprintln!("protocol-pipe-non-utf8-message"),
                            }
                        }
                        break;
                    }
                    Err(ERROR_MORE_DATA) => msg.extend_from_slice(&buffer),
                    Err(ERROR_BROKEN_PIPE) => break,
                    Err(e) => {
                        if running() {
                            eprintln!("protocol-pipe-read-failed: {e}");
                        }
                        break;
                    }
                }
            }
            unsafe {
                DisconnectNamedPipe(raw);
            }
        }
    }

    fn forward_protocol_uri(
        pipe_name: &str,
        protocol_uri: &str,
        connect_timeout: Duration,
    ) -> Result<(), String> {
        let pipe_handle = connect_to_primary_pipe(pipe_name, connect_timeout)?;
        let bytes = protocol_uri.as_bytes();
        let length = u32::try_from(bytes.len()).map_err(|_| "protocol-pipe-message-too-long")?;
        let bytes_written = pipe_io(
            pipe_handle.as_raw_handle(),
            None,
            PIPE_CONNECT_TIMEOUT.as_millis() as u32,
            |op| unsafe {
                WriteFile(
                    pipe_handle.as_raw_handle(),
                    bytes.as_ptr(),
                    length,
                    ptr::null_mut(),
                    op,
                )
            },
        )
        .map_err(|code| {
            format!(
                "protocol-pipe-write-failed: {}",
                std::io::Error::from_raw_os_error(code as i32)
            )
        })?;
        if bytes_written as usize != bytes.len() {
            return Err(format!(
                "protocol-pipe-write-short: expected={} actual={}",
                bytes.len(),
                bytes_written
            ));
        }
        Ok(())
    }

    fn connect_to_primary_pipe(
        pipe_name: &str,
        connect_timeout: Duration,
    ) -> Result<OwnedHandle, String> {
        let pipe_name = to_wide(pipe_name);
        let deadline = Instant::now() + connect_timeout;

        loop {
            let pipe_handle = unsafe {
                CreateFileW(
                    pipe_name.as_ptr(),
                    FILE_GENERIC_READ | FILE_GENERIC_WRITE,
                    0,
                    ptr::null::<SECURITY_ATTRIBUTES>(),
                    OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                    ptr::null_mut(),
                )
            };
            if pipe_handle != INVALID_HANDLE_VALUE {
                return Ok(unsafe { OwnedHandle::from_raw_handle(pipe_handle) });
            }

            let error_text = std::io::Error::last_os_error().to_string();
            if Instant::now() >= deadline {
                return Err(format!("protocol-pipe-open-failed: {}", error_text));
            }
            thread::sleep(PIPE_RETRY_INTERVAL);
        }
    }

    fn create_mutex(name: &str) -> HANDLE {
        let name = to_wide(name);
        unsafe { CreateMutexW(ptr::null::<SECURITY_ATTRIBUTES>(), 0, name.as_ptr()) }
    }

    fn create_pipe_instance(name: &str) -> HANDLE {
        let pipe_name = to_wide(name);
        unsafe {
            CreateNamedPipeW(
                pipe_name.as_ptr(),
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
                PIPE_UNLIMITED_INSTANCES,
                PIPE_BUFFER_BYTES as u32,
                PIPE_BUFFER_BYTES as u32,
                0,
                ptr::null::<SECURITY_ATTRIBUTES>(),
            )
        }
    }

    #[test]
    fn forwards_multiple_messages_and_cancels_an_idle_client() {
        use std::sync::mpsc;
        let pid = std::process::id();
        let mutex = format!(r"Local\YumeDisk.HostTest.{pid}");
        let pipe = format!(r"\\.\pipe\YumeDisk.HostTest.{pid}");
        let acquire = |uri: Option<&str>| {
            acquire_or_forward_named(uri, &mutex, &pipe, PIPE_CONNECT_TIMEOUT).unwrap()
        };
        let InstanceAction::Primary(primary) = acquire(None) else {
            panic!("expected primary")
        };
        let (tx, rx) = mpsc::channel();
        let listener = primary
            .start_activation_listener(move |msg| tx.send(msg).unwrap())
            .unwrap();
        for uri in [
            "yumedisk://diagnostics?action=start".to_string(),
            "盘".repeat(25000),
        ] {
            assert!(matches!(acquire(Some(&uri)), InstanceAction::Exit));
            assert_eq!(rx.recv_timeout(PIPE_CONNECT_TIMEOUT).unwrap(), uri);
        }
        let _idle = connect_to_primary_pipe(&pipe, PIPE_CONNECT_TIMEOUT).unwrap();
        let (done_tx, done_rx) = mpsc::channel();
        let shutdown = thread::spawn(move || {
            drop(listener);
            done_tx.send(()).unwrap();
        });
        done_rx
            .recv_timeout(Duration::from_secs(2))
            .expect("idle client blocked exit");
        shutdown.join().unwrap();
    }

    fn to_wide(value: &str) -> Vec<u16> {
        OsStr::new(value)
            .encode_wide()
            .chain(iter::once(0))
            .collect()
    }
}

#[cfg(not(target_os = "windows"))]
mod imp {
    pub enum InstanceAction {
        Primary(PrimaryInstance),
        Unavailable(std::io::Error),
        Exit,
    }

    pub struct PrimaryInstance;

    pub struct ActivationListener;

    pub fn acquire_or_forward_named(
        protocol_uri: Option<&str>,
        _mutex_name: &str,
        _pipe_name: &str,
        _connect_timeout: std::time::Duration,
    ) -> Result<InstanceAction, String> {
        let _ = protocol_uri;
        Ok(InstanceAction::Primary(PrimaryInstance))
    }

    impl PrimaryInstance {
        pub fn start_activation_listener<F>(&self, _: F) -> Result<ActivationListener, String>
        where
            F: Fn(String) + Send + 'static,
        {
            Ok(ActivationListener)
        }
    }
}

pub use imp::{ActivationListener, InstanceAction, PrimaryInstance, acquire_or_forward_named};
