#[cfg(target_os = "windows")]
mod imp {
    use host_runtime::activation::{InstanceAction, PrimaryInstance, acquire_or_forward_named};
    use std::ffi::OsStr;
    use std::iter;
    use std::os::windows::ffi::OsStrExt;
    use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
    use std::ptr;
    use std::sync::Arc;
    use std::thread;
    use std::time::Duration;
    use tauri::AppHandle;
    use windows_sys::Win32::Foundation::{CloseHandle, HANDLE};
    use windows_sys::Win32::System::Threading::{
        CreateEventW, INFINITE, SetEvent, WaitForSingleObject,
    };

    const SINGLE_INSTANCE_MUTEX_NAME: &str = "Local\\YumeDisk.TauriClient.Singleton";
    const SINGLE_INSTANCE_WAKE_EVENT_NAME: &str = "Local\\YumeDisk.TauriClient.WakeMainWindow";
    const ACTIVATION_PIPE_NAME: &str = r"\\.\pipe\YumeDisk.TauriClient.ProtocolActivation";
    pub struct SingleInstanceGuard {
        pub primary: Option<PrimaryInstance>,
        wake: Option<Arc<OwnedHandle>>,
    }
    pub enum StartupAction {
        Continue(SingleInstanceGuard),
        Exit,
    }
    pub fn initialize(uri: Option<&str>) -> Result<StartupAction, String> {
        match acquire_or_forward_named(
            uri,
            SINGLE_INSTANCE_MUTEX_NAME,
            ACTIVATION_PIPE_NAME,
            Duration::from_secs(5),
        )? {
            InstanceAction::Unavailable(error) => {
                eprintln!("single-instance-mutex-create-failed: {error}");
                Ok(StartupAction::Continue(SingleInstanceGuard {
                    primary: None,
                    wake: None,
                }))
            }
            InstanceAction::Exit => {
                if uri.is_none() {
                    signal_existing_instance();
                }
                Ok(StartupAction::Exit)
            }
            InstanceAction::Primary(primary) => {
                let raw = create_event(SINGLE_INSTANCE_WAKE_EVENT_NAME);
                let wake = (!raw.is_null())
                    .then(|| Arc::new(unsafe { OwnedHandle::from_raw_handle(raw) }));
                Ok(StartupAction::Continue(SingleInstanceGuard {
                    primary: Some(primary),
                    wake,
                }))
            }
        }
    }
    pub fn spawn_wake_listener(app: &AppHandle, guard: &SingleInstanceGuard, wake: fn(&AppHandle)) {
        let Some(event) = guard.wake.clone() else {
            return;
        };
        let app = app.clone();
        thread::spawn(move || {
            while unsafe { WaitForSingleObject(event.as_raw_handle(), INFINITE) } == 0 {
                let handle = app.clone();
                if app.run_on_main_thread(move || wake(&handle)).is_err() {
                    break;
                }
            }
        });
    }

    fn signal_existing_instance() {
        let wake_event_handle = create_event(SINGLE_INSTANCE_WAKE_EVENT_NAME);
        if !wake_event_handle.is_null() {
            unsafe {
                SetEvent(wake_event_handle);
            }
            unsafe {
                CloseHandle(wake_event_handle);
            }
        }
    }

    fn create_event(name: &str) -> HANDLE {
        let name = to_wide(name);
        unsafe { CreateEventW(ptr::null(), 0, 0, name.as_ptr()) }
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
    pub struct SingleInstanceGuard {
        pub primary: Option<host_runtime::activation::PrimaryInstance>,
    }
    pub enum StartupAction {
        Continue(SingleInstanceGuard),
        Exit,
    }
    pub fn initialize(_: Option<&str>) -> Result<StartupAction, String> {
        Ok(StartupAction::Continue(SingleInstanceGuard {
            primary: None,
        }))
    }
    pub fn spawn_wake_listener(_: &AppHandle, _: &SingleInstanceGuard, _: fn(&AppHandle)) {}
}
pub use imp::*;
