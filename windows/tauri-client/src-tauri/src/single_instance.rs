#[cfg(target_os = "windows")]
mod imp {
    use std::ffi::OsStr;
    use std::iter;
    use std::os::windows::ffi::OsStrExt;
    use std::ptr;
    use std::thread;
    use std::time::Duration;
    use std::time::Instant;

    use tauri::AppHandle;
    use windows_sys::Win32::Foundation::{
        CloseHandle, ERROR_ALREADY_EXISTS, ERROR_BROKEN_PIPE, ERROR_MORE_DATA,
        ERROR_PIPE_CONNECTED, HANDLE, INVALID_HANDLE_VALUE,
    };
    use windows_sys::Win32::Security::SECURITY_ATTRIBUTES;
    use windows_sys::Win32::Storage::FileSystem::{
        CreateFileW, FILE_ATTRIBUTE_NORMAL, FILE_GENERIC_READ, FILE_GENERIC_WRITE, OPEN_EXISTING,
        PIPE_ACCESS_DUPLEX, ReadFile, WriteFile,
    };
    use windows_sys::Win32::System::Pipes::{
        ConnectNamedPipe, CreateNamedPipeW, DisconnectNamedPipe, PIPE_READMODE_MESSAGE,
        PIPE_TYPE_MESSAGE, PIPE_UNLIMITED_INSTANCES, PIPE_WAIT,
    };
    use windows_sys::Win32::System::Threading::{
        CreateEventW, CreateMutexW, INFINITE, SetEvent, WaitForSingleObject,
    };

    const SINGLE_INSTANCE_MUTEX_NAME: &str = "Local\\YumeDisk.TauriClient.Singleton";
    const SINGLE_INSTANCE_WAKE_EVENT_NAME: &str = "Local\\YumeDisk.TauriClient.WakeMainWindow";
    const ACTIVATION_PIPE_NAME: &str = r"\\.\pipe\YumeDisk.TauriClient.ProtocolActivation";
    const PIPE_BUFFER_BYTES: usize = 64 * 1024;
    const PIPE_CONNECT_TIMEOUT: Duration = Duration::from_secs(5);
    const PIPE_RETRY_INTERVAL: Duration = Duration::from_millis(50);

    type RawHandle = usize;

    pub struct SingleInstanceGuard {
        mutex_handle: RawHandle,
        wake_event_handle: RawHandle,
    }

    impl Drop for SingleInstanceGuard {
        fn drop(&mut self) {
            close_raw_handle(self.wake_event_handle);
            close_raw_handle(self.mutex_handle);
        }
    }

    pub enum StartupAction {
        Continue(SingleInstanceGuard),
        Exit,
    }

    pub fn initialize(protocol_uri: Option<&str>) -> Result<StartupAction, String> {
        let mutex_handle = create_mutex(SINGLE_INSTANCE_MUTEX_NAME);
        if mutex_handle.is_null() {
            return Ok(StartupAction::Continue(SingleInstanceGuard {
                mutex_handle: raw_handle(mutex_handle),
                wake_event_handle: 0,
            }));
        }

        let last_error = std::io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or_default() as u32;
        if last_error == ERROR_ALREADY_EXISTS {
            if let Some(protocol_uri) = protocol_uri {
                forward_protocol_uri(protocol_uri)?;
            } else {
                signal_existing_instance();
            }
            close_handle(mutex_handle);
            return Ok(StartupAction::Exit);
        }

        let wake_event_handle = create_event(SINGLE_INSTANCE_WAKE_EVENT_NAME);
        Ok(StartupAction::Continue(SingleInstanceGuard {
            mutex_handle: raw_handle(mutex_handle),
            wake_event_handle: raw_handle(wake_event_handle),
        }))
    }

    pub fn spawn_wake_listener(app: &AppHandle, guard: &SingleInstanceGuard, wake: fn(&AppHandle)) {
        if guard.wake_event_handle == 0 {
            return;
        }

        let app = app.clone();
        let wake_event_handle = guard.wake_event_handle;

        thread::spawn(move || {
            loop {
                let wait_result =
                    unsafe { WaitForSingleObject(handle_from_raw(wake_event_handle), INFINITE) };
                if wait_result != 0 {
                    break;
                }

                let app_handle = app.clone();
                let _ = app.run_on_main_thread(move || {
                    wake(&app_handle);
                });
            }
        });
    }

    pub fn spawn_protocol_listener<F>(handler: F) -> Result<(), String>
    where
        F: Fn(String) + Send + 'static,
    {
        thread::Builder::new()
            .name("tauri-client-protocol-listener".to_string())
            .spawn(move || activation_listener_loop(handler))
            .map(|_| ())
            .map_err(|error| format!("protocol-listener-spawn-failed: {}", error))
    }

    fn signal_existing_instance() {
        let wake_event_handle = create_event(SINGLE_INSTANCE_WAKE_EVENT_NAME);
        if !wake_event_handle.is_null() {
            unsafe {
                SetEvent(wake_event_handle);
            }
            close_handle(wake_event_handle);
        }
    }

    fn activation_listener_loop<F>(handler: F)
    where
        F: Fn(String),
    {
        loop {
            let pipe_handle = create_pipe_instance();
            if pipe_handle == INVALID_HANDLE_VALUE {
                eprintln!(
                    "browser_import_preview_error reason=\"protocol-pipe-create-failed\" status=0 entry=\"-\""
                );
                break;
            }

            if !connect_pipe_client(pipe_handle) {
                close_handle(pipe_handle);
                eprintln!(
                    "browser_import_preview_error reason=\"protocol-pipe-connect-failed\" status=0 entry=\"-\""
                );
                break;
            }

            match read_pipe_message(pipe_handle) {
                Ok(Some(protocol_uri)) => handler(protocol_uri),
                Ok(None) => {}
                Err(error) => {
                    eprintln!(
                        "browser_import_preview_error reason=\"{}\" status=0 entry=\"-\"",
                        error
                    );
                }
            }

            unsafe {
                DisconnectNamedPipe(pipe_handle);
            }
            close_handle(pipe_handle);
        }
    }

    fn forward_protocol_uri(protocol_uri: &str) -> Result<(), String> {
        let pipe_handle = connect_to_primary_pipe()?;
        let bytes = protocol_uri.as_bytes();
        let mut bytes_written = 0_u32;
        let wrote = unsafe {
            WriteFile(
                pipe_handle,
                bytes.as_ptr(),
                bytes.len() as u32,
                &mut bytes_written,
                ptr::null_mut(),
            )
        };
        close_handle(pipe_handle);
        if wrote == 0 {
            return Err(format!(
                "protocol-pipe-write-failed: {}",
                std::io::Error::last_os_error()
            ));
        }
        if bytes_written as usize != bytes.len() {
            return Err(format!(
                "protocol-pipe-write-short: expected={} actual={}",
                bytes.len(),
                bytes_written
            ));
        }
        Ok(())
    }

    fn connect_to_primary_pipe() -> Result<HANDLE, String> {
        let pipe_name = to_wide(ACTIVATION_PIPE_NAME);
        let deadline = Instant::now() + PIPE_CONNECT_TIMEOUT;

        loop {
            let pipe_handle = unsafe {
                CreateFileW(
                    pipe_name.as_ptr(),
                    FILE_GENERIC_READ | FILE_GENERIC_WRITE,
                    0,
                    ptr::null::<SECURITY_ATTRIBUTES>(),
                    OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL,
                    ptr::null_mut(),
                )
            };
            if pipe_handle != INVALID_HANDLE_VALUE {
                return Ok(pipe_handle);
            }

            let error_text = std::io::Error::last_os_error().to_string();
            if Instant::now() >= deadline {
                return Err(format!("protocol-pipe-open-failed: {}", error_text));
            }
            thread::sleep(PIPE_RETRY_INTERVAL);
        }
    }

    fn connect_pipe_client(pipe_handle: HANDLE) -> bool {
        let connected = unsafe { ConnectNamedPipe(pipe_handle, ptr::null_mut()) };
        if connected != 0 {
            return true;
        }

        let error_code = std::io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or_default() as u32;
        error_code == ERROR_PIPE_CONNECTED
    }

    fn read_pipe_message(pipe_handle: HANDLE) -> Result<Option<String>, String> {
        let mut message = Vec::new();
        let mut buffer = vec![0_u8; PIPE_BUFFER_BYTES];

        loop {
            let mut bytes_read = 0_u32;
            let read = unsafe {
                ReadFile(
                    pipe_handle,
                    buffer.as_mut_ptr(),
                    buffer.len() as u32,
                    &mut bytes_read,
                    ptr::null_mut(),
                )
            };
            if bytes_read != 0 {
                message.extend_from_slice(&buffer[..bytes_read as usize]);
            }
            if read != 0 {
                break;
            }

            let error_code = std::io::Error::last_os_error()
                .raw_os_error()
                .unwrap_or_default() as u32;
            if error_code == ERROR_MORE_DATA {
                continue;
            }
            if error_code == ERROR_BROKEN_PIPE {
                break;
            }
            return Err(format!(
                "protocol-pipe-read-failed: {}",
                std::io::Error::from_raw_os_error(error_code as i32)
            ));
        }

        if message.is_empty() {
            return Ok(None);
        }

        String::from_utf8(message)
            .map(Some)
            .map_err(|_| "protocol-pipe-non-utf8-message".to_string())
    }

    fn create_mutex(name: &str) -> HANDLE {
        let name = to_wide(name);
        unsafe { CreateMutexW(ptr::null::<SECURITY_ATTRIBUTES>(), 0, name.as_ptr()) }
    }

    fn create_event(name: &str) -> HANDLE {
        let name = to_wide(name);
        unsafe { CreateEventW(ptr::null::<SECURITY_ATTRIBUTES>(), 0, 0, name.as_ptr()) }
    }

    fn create_pipe_instance() -> HANDLE {
        let pipe_name = to_wide(ACTIVATION_PIPE_NAME);
        unsafe {
            CreateNamedPipeW(
                pipe_name.as_ptr(),
                PIPE_ACCESS_DUPLEX,
                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
                PIPE_UNLIMITED_INSTANCES,
                PIPE_BUFFER_BYTES as u32,
                PIPE_BUFFER_BYTES as u32,
                0,
                ptr::null::<SECURITY_ATTRIBUTES>(),
            )
        }
    }

    fn close_handle(handle: HANDLE) {
        if !handle.is_null() && handle != INVALID_HANDLE_VALUE {
            unsafe {
                CloseHandle(handle);
            }
        }
    }

    fn close_raw_handle(handle: RawHandle) {
        if handle != 0 {
            close_handle(handle_from_raw(handle));
        }
    }

    fn raw_handle(handle: HANDLE) -> RawHandle {
        handle as RawHandle
    }

    fn handle_from_raw(handle: RawHandle) -> HANDLE {
        handle as HANDLE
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
    use tauri::AppHandle;

    pub struct SingleInstanceGuard;

    pub enum StartupAction {
        Continue(SingleInstanceGuard),
        Exit,
    }

    pub fn initialize(_: Option<&str>) -> Result<StartupAction, String> {
        Ok(StartupAction::Continue(SingleInstanceGuard))
    }

    pub fn spawn_wake_listener(_: &AppHandle, _: &SingleInstanceGuard, _: fn(&AppHandle)) {}

    pub fn spawn_protocol_listener<F>(_: F) -> Result<(), String>
    where
        F: Fn(String) + Send + 'static,
    {
        Ok(())
    }
}

pub use imp::{
    SingleInstanceGuard, StartupAction, initialize, spawn_protocol_listener, spawn_wake_listener,
};
