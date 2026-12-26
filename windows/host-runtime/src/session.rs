//! 当前 BackendRust 会话的持有者。
//!
//! BackendRust v2 的 `Session` 是一次性对象：一次打开到关闭。CLI 的会话测试会反复
//! 关闭并重新打开会话，这里只保存当前会话并在打开/关闭时替换它，不复制 BackendRust
//! 的任何逻辑。

use std::collections::BTreeSet;
use std::sync::Arc;
use std::sync::Mutex;
use std::time::Duration;

use backend_rust::BackendDiagnosticHandle;
use backend_rust::BackendDiagnosticSnapshot;
use backend_rust::ComponentVersionSnapshot;
use backend_rust::CreateDiskErrorKind;
use backend_rust::Disk;
use backend_rust::DiskParams;
use backend_rust::DiskSnapshot;
use backend_rust::DiskWaitSnapshot;
use backend_rust::Event;
use backend_rust::Media;
use backend_rust::RemovePolicy;
use backend_rust::Session;
use backend_rust::SessionConfig;
use backend_rust::SessionError;
use backend_rust::SessionSnapshot;
use backend_rust::SessionStats;

/// 一次建盘失败的错误码和仍可重试的媒体对象。
pub struct DiskCreateFailure {
    pub code: String,
    pub media: Arc<dyn Media>,
}

#[derive(Default)]
struct SlotState {
    config: SessionConfig,
    current: Option<Arc<Session>>,
    #[cfg(feature = "test-support")]
    close_calls: usize,
}

#[derive(Clone, Default)]
pub struct SessionSlot {
    state: Arc<Mutex<SlotState>>,
}

impl SessionSlot {
    pub fn new() -> Self {
        Self::default()
    }

    fn lock_state(&self) -> std::sync::MutexGuard<'_, SlotState> {
        self.state
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
    }

    fn current(&self) -> Option<Arc<Session>> {
        self.lock_state().current.clone()
    }

    pub fn open(&self) -> Result<(), SessionError> {
        let mut state = self.lock_state();
        if state.current.is_none() {
            state.current = Some(Arc::new(Session::open(state.config.clone())?));
        }
        Ok(())
    }

    pub fn close(&self) {
        let session = {
            let mut state = self.lock_state();
            #[cfg(feature = "test-support")]
            {
                state.close_calls += 1;
            }
            state.current.take()
        };
        if let Some(session) = session {
            session.close();
        }
    }

    #[cfg(feature = "test-support")]
    pub fn close_calls(&self) -> usize {
        self.lock_state().close_calls
    }

    pub fn is_open(&self) -> bool {
        self.lock_state().current.is_some()
    }

    pub fn set_session_config(&self, config: SessionConfig) {
        let mut state = self.lock_state();
        if state.current.is_none() {
            state.config = config;
        }
    }

    pub fn session_config(&self) -> SessionConfig {
        self.lock_state().config.clone()
    }

    pub fn query_component_version_snapshot(&self) -> ComponentVersionSnapshot {
        match self.current() {
            Some(session) => session.component_version_snapshot(),
            None => backend_rust::query_component_version_snapshot(),
        }
    }

    pub fn query_max_disk_count(&self) -> u32 {
        self.query_component_version_snapshot().max_disk_count
    }

    pub fn session_state_text(&self) -> String {
        match self.current() {
            Some(session) => session.session_state_text(),
            None => "lifecycle=closed".to_string(),
        }
    }

    /// generic 与 tests 共用的建盘入口：统一映射会话未打开和建盘错误。
    pub fn create_disk(
        &self,
        params: DiskParams,
        media: Arc<dyn Media>,
    ) -> Result<u32, DiskCreateFailure> {
        let Some(session) = self.current() else {
            return Err(DiskCreateFailure {
                code: "session-not-open".to_string(),
                media,
            });
        };
        match session.create_disk(params, media) {
            Ok(disk) => Ok(disk.device_id()),
            Err(error) => {
                let code = create_error_code(&error.kind);
                let media = error.into_media().expect("failed create returns media");
                Err(DiskCreateFailure { code, media })
            }
        }
    }

    pub fn snapshot_disks(&self) -> Vec<DiskSnapshot> {
        self.current()
            .map(|session| {
                session
                    .disks()
                    .iter()
                    .map(Disk::snapshot)
                    .collect::<Vec<_>>()
            })
            .unwrap_or_default()
    }

    pub fn snapshot(&self) -> Option<SessionSnapshot> {
        self.current().map(|session| session.snapshot())
    }

    pub fn stats(&self) -> Option<SessionStats> {
        self.current().map(|session| session.stats())
    }

    pub fn log_lines(&self) -> Vec<String> {
        self.current()
            .map(|session| session.log_lines())
            .unwrap_or_default()
    }

    pub fn diagnostic_handle(&self) -> Option<BackendDiagnosticHandle> {
        self.current().map(|session| session.diagnostic_handle())
    }

    pub fn diagnostic_snapshot(&self) -> Option<BackendDiagnosticSnapshot> {
        self.current()?.diagnostic_handle().try_snapshot()
    }

    pub fn worst_disk_wait_state(&self) -> Option<DiskWaitSnapshot> {
        self.current()?
            .diagnostic_handle()
            .try_worst_disk_wait_state()
    }

    pub fn first_free_device_id(&self) -> Option<u32> {
        let Some(session) = self.current() else {
            return Some(1);
        };
        let used: BTreeSet<u32> = session.disks().iter().map(Disk::device_id).collect();
        let mut candidate = 1u32;
        loop {
            if !used.contains(&candidate) {
                return Some(candidate);
            }
            candidate = candidate.checked_add(1)?;
        }
    }

    fn disk(&self, device_id: u32) -> Result<Option<Disk>, String> {
        let session = self.current().ok_or_else(|| "session-closing".to_owned())?;
        Ok(session
            .disks()
            .into_iter()
            .find(|disk| disk.device_id() == device_id))
    }

    pub fn notify_data_changed(&self, device_id: u32) -> Result<(), String> {
        let Some(disk) = self.disk(device_id)? else {
            return Err("devid-not-found".to_string());
        };
        disk.notify_data_changed()
            .map_err(|error| error.to_string())
    }

    /// 按 devid 删除一块盘；盘不存在时按 `Ok(None)` 返回。
    pub fn remove_disk(
        &self,
        device_id: u32,
        policy: RemovePolicy,
    ) -> Result<Option<Arc<dyn Media>>, String> {
        let Some(disk) = self.disk(device_id)? else {
            return Ok(None);
        };
        disk.remove(policy)
            .map_err(|error| remove_error_code(&error))
    }

    pub fn next_event(&self, timeout: Duration) -> Option<Event> {
        self.current()?.next_event(Some(timeout))
    }
}

pub fn remove_error_code(error: &backend_rust::RemoveError) -> String {
    match error {
        backend_rust::RemoveError::SessionClosing => "session-closing".to_string(),
        backend_rust::RemoveError::DiskCreating => "disk-creating".to_string(),
        backend_rust::RemoveError::RemoveFailed(status) => {
            format!("remove-failed(0x{:08X})", *status as u32)
        }
    }
}

fn create_error_code(kind: &CreateDiskErrorKind) -> String {
    match kind {
        CreateDiskErrorKind::InvalidConfig => "invalid-config".to_string(),
        CreateDiskErrorKind::MediaSizeMismatch => "media-size-mismatch".to_string(),
        CreateDiskErrorKind::DeviceIdInUse => "devid-already-exists".to_string(),
        CreateDiskErrorKind::NoFreeDeviceId => "no-free-devid".to_string(),
        CreateDiskErrorKind::AppKernel(status) => format!("0x{:08X}", *status as u32),
        CreateDiskErrorKind::SessionClosing => "session-closing".to_string(),
    }
}

pub fn format_session_error(error: &SessionError) -> String {
    match error {
        SessionError::InvalidConfig => "invalid-config".to_string(),
        SessionError::AppKernel(status) => format!("0x{:08X}", *status as u32),
        SessionError::Win32(code) => format!("win32({code})"),
    }
}
