//! 当前 BackendRust 会话的持有者。
//!
//! BackendRust v2 的 `Session` 是一次性对象：一次打开到关闭。tauri-client 在启动时
//! 恢复配置后打开一次会话，关闭/失效后允许重新打开，这里只保存当前会话并把调用
//! 转发到 `Session` / `Disk`，不复制 BackendRust 的任何数据面逻辑。

use std::sync::Arc;
use std::sync::Mutex;
use std::time::Duration;

use backend_rust::BackendDiagnosticHandle;
use backend_rust::ComponentVersionSnapshot;
use backend_rust::CreateDiskErrorKind;
use backend_rust::DiskParams;
use backend_rust::DiskSnapshot;
use backend_rust::Event;
use backend_rust::Media;
use backend_rust::NotifyError;
use backend_rust::RemoveError;
use backend_rust::RemovePolicy;
use backend_rust::Session;
use backend_rust::SessionConfig;
use backend_rust::SessionError;

struct SlotState {
    config: SessionConfig,
    current: Option<Arc<Session>>,
    last_open_error: Option<SessionError>,
}

#[derive(Clone)]
pub struct SessionSlot {
    state: Arc<Mutex<SlotState>>,
}

impl Default for SessionSlot {
    fn default() -> Self {
        Self::new()
    }
}

impl SessionSlot {
    pub fn new() -> Self {
        Self {
            state: Arc::new(Mutex::new(SlotState {
                config: SessionConfig::default(),
                current: None,
                last_open_error: None,
            })),
        }
    }

    fn lock_state(&self) -> std::sync::MutexGuard<'_, SlotState> {
        self.state
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
    }

    fn current(&self) -> Option<Arc<Session>> {
        self.lock_state().current.clone()
    }

    pub(crate) fn open(&self) -> bool {
        let mut state = self.lock_state();
        if state.current.is_some() {
            return true;
        }
        match Session::open(state.config.clone()) {
            Ok(session) => {
                state.current = Some(Arc::new(session));
                state.last_open_error = None;
                true
            }
            Err(error) => {
                state.last_open_error = Some(error);
                false
            }
        }
    }

    pub(crate) fn close(&self) {
        let session = {
            let mut state = self.lock_state();
            state.last_open_error = None;
            state.current.take()
        };
        if let Some(session) = session {
            session.close();
        }
    }

    pub(crate) fn set_session_config(&self, config: SessionConfig) -> Result<(), String> {
        let mut state = self.lock_state();
        if state.current.is_some() {
            return Ok(());
        }
        state.config = config;
        state.last_open_error = None;
        Ok(())
    }

    pub(crate) fn session_config(&self) -> SessionConfig {
        self.lock_state().config.clone()
    }

    pub(crate) fn query_session_state_text(&self) -> String {
        let state = self.lock_state();
        if let Some(session) = &state.current {
            return session.session_state_text();
        }
        match &state.last_open_error {
            Some(error) => format!("open-failed({})", format_session_error(error)),
            None => "lifecycle=closed".to_string(),
        }
    }

    pub(crate) fn query_component_version_snapshot(&self) -> ComponentVersionSnapshot {
        match self.current() {
            Some(session) => session.component_version_snapshot(),
            None => backend_rust::query_component_version_snapshot(),
        }
    }

    pub(crate) fn query_max_disk_count(&self) -> u32 {
        self.query_component_version_snapshot().max_disk_count
    }

    pub(crate) fn snapshot_disks(&self) -> Vec<DiskSnapshot> {
        self.current()
            .map(|session| {
                session
                    .disks()
                    .into_iter()
                    .map(|disk| disk.snapshot())
                    .collect()
            })
            .unwrap_or_default()
    }

    pub(crate) fn diagnostic_handle(&self) -> Option<BackendDiagnosticHandle> {
        self.current().map(|session| session.diagnostic_handle())
    }

    pub(crate) fn next_event(&self, timeout: Option<Duration>) -> Option<Event> {
        self.current()?.next_event(timeout)
    }

    pub(crate) fn try_create_managed_disk(
        &self,
        params: DiskParams,
        media: Arc<dyn Media>,
        mut out_error_text: Option<&mut String>,
    ) -> Result<u32, Arc<dyn Media>> {
        let Some(session) = self.current() else {
            fill_error_text(&mut out_error_text, "session-closing");
            return Err(media);
        };
        match session.create_disk(params, media) {
            Ok(disk) => Ok(disk.device_id()),
            Err(error) => {
                let code = create_error_code(&error.kind);
                fill_error_text(&mut out_error_text, code.as_str());
                Err(error
                    .into_media()
                    .expect("create_disk always returns the media on failure"))
            }
        }
    }

    fn remove_disk_by_device_id(
        &self,
        device_id: u32,
        policy: RemovePolicy,
        mut out_error_text: Option<&mut String>,
    ) -> Result<Option<Arc<dyn Media>>, String> {
        let Some(session) = self.current() else {
            let code = "session-closing".to_string();
            fill_error_text(&mut out_error_text, code.as_str());
            return Err(code);
        };
        let Some(disk) = session
            .disks()
            .into_iter()
            .find(|disk| disk.device_id() == device_id)
        else {
            return Ok(None);
        };
        match disk.remove(policy) {
            Ok(media) => Ok(media),
            Err(error) => {
                let code = remove_error_code(&error);
                fill_error_text(&mut out_error_text, code.as_str());
                Err(code)
            }
        }
    }

    pub(crate) fn cold_eject_managed_disk_with_media(
        &self,
        device_id: u32,
        out_error_text: Option<&mut String>,
    ) -> Result<Option<Arc<dyn Media>>, String> {
        self.remove_disk_by_device_id(device_id, RemovePolicy::Discard, out_error_text)
    }

    pub(crate) fn notify_managed_disk_data_changed(
        &self,
        device_id: u32,
        mut out_error_text: Option<&mut String>,
    ) -> bool {
        let Some(session) = self.current() else {
            fill_error_text(&mut out_error_text, "session-closing");
            return false;
        };
        let Some(disk) = session
            .disks()
            .into_iter()
            .find(|disk| disk.device_id() == device_id)
        else {
            fill_error_text(&mut out_error_text, "devid-not-found");
            return false;
        };
        match disk.notify_data_changed() {
            Ok(()) => true,
            Err(error) => {
                fill_error_text(&mut out_error_text, notify_error_code(&error));
                false
            }
        }
    }
}

fn fill_error_text(out_error_text: &mut Option<&mut String>, code: &str) {
    if let Some(out) = out_error_text.as_deref_mut() {
        *out = code.to_string();
    }
}

fn format_session_error(error: &SessionError) -> String {
    match error {
        SessionError::InvalidConfig => "invalid-config".to_string(),
        SessionError::AppKernel(status) => format!("0x{:08X}", *status as u32),
        SessionError::Win32(code) => format!("win32({code})"),
    }
}

pub(crate) fn create_error_code(kind: &CreateDiskErrorKind) -> String {
    match kind {
        CreateDiskErrorKind::InvalidConfig => "invalid-config".to_string(),
        CreateDiskErrorKind::MediaSizeMismatch => "media-size-mismatch".to_string(),
        CreateDiskErrorKind::DeviceIdInUse => "devid-already-exists".to_string(),
        CreateDiskErrorKind::NoFreeDeviceId => "no-free-devid".to_string(),
        CreateDiskErrorKind::AppKernel(status) => format!("0x{:08X}", *status as u32),
        CreateDiskErrorKind::SessionClosing => "session-closing".to_string(),
    }
}

pub(crate) fn remove_error_code(error: &RemoveError) -> String {
    match error {
        RemoveError::SessionClosing => "session-closing".to_string(),
        RemoveError::DiskCreating => "disk-creating".to_string(),
        RemoveError::RemoveFailed(status) => {
            format!("remove-failed(0x{:08X})", *status as u32)
        }
    }
}

fn notify_error_code(error: &NotifyError) -> &'static str {
    match error {
        NotifyError::SessionClosing => "session-closing",
        NotifyError::DiskGone => "devid-not-found",
        NotifyError::NotRunning => "disk-not-running",
        NotifyError::AppKernel(_) => "notify-failed",
    }
}
