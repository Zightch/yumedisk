#[cfg(target_os = "windows")]
mod imp {
    use std::ffi::OsStr;
    use std::iter;
    use std::os::windows::ffi::OsStrExt;
    use std::ptr;
    use std::sync::Arc;
    use std::sync::atomic::AtomicBool;
    use std::sync::atomic::Ordering;
    use std::thread;
    use std::time::Duration;
    use std::time::Instant;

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
    use windows_sys::Win32::System::Threading::CreateMutexW;

    const SINGLE_INSTANCE_MUTEX_NAME: &str = "Local\\YumeDisk.RustCli.Singleton";
    const ACTIVATION_PIPE_NAME: &str = r"\\.\pipe\YumeDisk.RustCli.ProtocolActivation";
    const PIPE_BUFFER_BYTES: usize = 64 * 1024;
    const PIPE_CONNECT_TIMEOUT: Duration = Duration::from_secs(5);
    const PIPE_RETRY_INTERVAL: Duration = Duration::from_millis(50);

    type RawHandle = usize;

    pub enum InstanceAction {
        Primary(PrimaryInstance),
        Exit,
    }

    pub struct PrimaryInstance {
        mutex_handle: RawHandle,
    }

    impl Drop for PrimaryInstance {
        fn drop(&mut self) {
            close_raw_handle(self.mutex_handle);
        }
    }

    pub struct ActivationListener {
        stop_requested: Arc<AtomicBool>,
        thread: Option<thread::JoinHandle<()>>,
    }

    impl Drop for ActivationListener {
        fn drop(&mut self) {
            self.stop_requested.store(true, Ordering::Release);
            let _ = poke_pipe_listener();
            if let Some(thread) = self.thread.take() {
                let _ = thread.join();
            }
        }
    }

    pub fn acquire_or_forward(protocol_uri: Option<&str>) -> Result<InstanceAction, String> {
        acquire_or_forward_named(
            protocol_uri,
            SINGLE_INSTANCE_MUTEX_NAME,
            ACTIVATION_PIPE_NAME,
            PIPE_CONNECT_TIMEOUT,
        )
    }

    pub(crate) fn acquire_or_forward_named(
        protocol_uri: Option<&str>,
        mutex_name: &str,
        pipe_name: &str,
        connect_timeout: Duration,
    ) -> Result<InstanceAction, String> {
        let mutex_handle = create_mutex(mutex_name);
        if mutex_handle.is_null() {
            return Err(format!(
                "single-instance-mutex-create-failed: {}",
                std::io::Error::last_os_error()
            ));
        }

        let last_error = std::io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or_default() as u32;
        if last_error == ERROR_ALREADY_EXISTS {
            if let Some(protocol_uri) = protocol_uri {
                forward_protocol_uri(pipe_name, protocol_uri, connect_timeout)?;
            }
            close_handle(mutex_handle);
            return Ok(InstanceAction::Exit);
        }

        Ok(InstanceAction::Primary(PrimaryInstance {
            mutex_handle: raw_handle(mutex_handle),
        }))
    }

    impl PrimaryInstance {
        pub fn start_activation_listener<F>(&self, handler: F) -> Result<ActivationListener, String>
        where
            F: Fn(String) + Send + 'static,
        {
            let stop_requested = Arc::new(AtomicBool::new(false));
            let stop_flag = Arc::clone(&stop_requested);
            let thread = thread::Builder::new()
                .name("rust-cli-protocol-listener".to_string())
                .spawn(move || activation_listener_loop(stop_flag, handler))
                .map_err(|error| format!("protocol-listener-spawn-failed: {}", error))?;

            Ok(ActivationListener {
                stop_requested,
                thread: Some(thread),
            })
        }
    }

    fn activation_listener_loop<F>(stop_requested: Arc<AtomicBool>, handler: F)
    where
        F: Fn(String),
    {
        while !stop_requested.load(Ordering::Acquire) {
            let pipe_handle = create_pipe_instance();
            if pipe_handle == INVALID_HANDLE_VALUE {
                eprintln!(
                    "error: protocol-pipe-create-failed: {}",
                    std::io::Error::last_os_error()
                );
                break;
            }

            if !connect_pipe_client(pipe_handle) {
                close_handle(pipe_handle);
                if stop_requested.load(Ordering::Acquire) {
                    break;
                }
                eprintln!(
                    "error: protocol-pipe-connect-failed: {}",
                    std::io::Error::last_os_error()
                );
                break;
            }

            match read_pipe_message(pipe_handle) {
                Ok(Some(protocol_uri)) => {
                    if !stop_requested.load(Ordering::Acquire) {
                        handler(protocol_uri);
                    }
                }
                Ok(None) => {}
                Err(error) => {
                    if !stop_requested.load(Ordering::Acquire) {
                        eprintln!("error: {}", error);
                    }
                }
            }

            unsafe {
                DisconnectNamedPipe(pipe_handle);
            }
            close_handle(pipe_handle);
        }
    }

    fn forward_protocol_uri(
        pipe_name: &str,
        protocol_uri: &str,
        connect_timeout: Duration,
    ) -> Result<(), String> {
        let pipe_handle = connect_to_primary_pipe(pipe_name, connect_timeout)?;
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

    fn poke_pipe_listener() -> Result<(), String> {
        let pipe_handle = connect_to_primary_pipe(ACTIVATION_PIPE_NAME, PIPE_CONNECT_TIMEOUT)?;
        close_handle(pipe_handle);
        Ok(())
    }

    fn connect_to_primary_pipe(
        pipe_name: &str,
        connect_timeout: Duration,
    ) -> Result<HANDLE, String> {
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
    pub enum InstanceAction {
        Primary(PrimaryInstance),
        Exit,
    }

    pub struct PrimaryInstance;

    pub struct ActivationListener;

    pub fn acquire_or_forward(_: Option<&str>) -> Result<InstanceAction, String> {
        Ok(InstanceAction::Primary(PrimaryInstance))
    }

    pub(crate) fn acquire_or_forward_named(
        protocol_uri: Option<&str>,
        _mutex_name: &str,
        _pipe_name: &str,
        _connect_timeout: std::time::Duration,
    ) -> Result<InstanceAction, String> {
        acquire_or_forward(protocol_uri)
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

#[cfg(test)]
pub(crate) use imp::acquire_or_forward_named;
pub use imp::{InstanceAction, PrimaryInstance, acquire_or_forward};
