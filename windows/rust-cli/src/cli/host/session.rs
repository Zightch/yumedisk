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
use backend_rust::CreateDiskErrorKind;
use backend_rust::Disk;
use backend_rust::DiskSnapshot;
use backend_rust::DiskWaitSnapshot;
use backend_rust::Event;
use backend_rust::Media;
use backend_rust::RemovePolicy;
use backend_rust::Session;
use backend_rust::SessionConfig;
use backend_rust::SessionSnapshot;
use backend_rust::SessionStats;

pub(crate) struct SessionSlot {
    current: Mutex<Option<Arc<Session>>>,
}

impl SessionSlot {
    pub(crate) fn new() -> Self {
        Self {
            current: Mutex::new(None),
        }
    }

    pub(crate) fn open(&self) -> Result<(), String> {
        let mut current = self
            .current
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if current.is_some() {
            return Ok(());
        }
        let session = Session::open(SessionConfig::default()).map_err(|error| error.to_string())?;
        *current = Some(Arc::new(session));
        Ok(())
    }

    pub(crate) fn close(&self) {
        let session = self
            .current
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .take();
        if let Some(session) = session {
            session.close();
        }
    }

    pub(crate) fn current(&self) -> Option<Arc<Session>> {
        self.current
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .clone()
    }

    pub(crate) fn session_state_text(&self) -> String {
        match self.current() {
            Some(session) => session.session_state_text(),
            None => "lifecycle=closed".to_string(),
        }
    }

    pub(crate) fn snapshot_disks(&self) -> Vec<DiskSnapshot> {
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

    pub(crate) fn snapshot(&self) -> Option<SessionSnapshot> {
        self.current().map(|session| session.snapshot())
    }

    pub(crate) fn stats(&self) -> Option<SessionStats> {
        self.current().map(|session| session.stats())
    }

    pub(crate) fn log_lines(&self) -> Vec<String> {
        self.current()
            .map(|session| session.log_lines())
            .unwrap_or_default()
    }

    pub(crate) fn diagnostic_handle(&self) -> Option<BackendDiagnosticHandle> {
        self.current()
            .map(|session| session.diagnostic_handle())
    }

    pub(crate) fn diagnostic_snapshot(&self) -> Option<BackendDiagnosticSnapshot> {
        self.current()?.diagnostic_handle().try_snapshot()
    }

    pub(crate) fn worst_disk_wait_state(&self) -> Option<DiskWaitSnapshot> {
        self.current()?
            .diagnostic_handle()
            .try_worst_disk_wait_state()
    }

    pub(crate) fn first_free_device_id(&self) -> Option<u32> {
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

    pub(crate) fn notify_data_changed(&self, device_id: u32) -> Result<(), String> {
        let Some(session) = self.current() else {
            return Err("session-not-open".to_string());
        };
        let Some(disk) = session
            .disks()
            .into_iter()
            .find(|disk| disk.device_id() == device_id)
        else {
            return Err("devid-not-found".to_string());
        };
        disk.notify_data_changed().map_err(|error| error.to_string())
    }

    /// 按 devid 删除一块盘；盘不存在时按 `Ok(None)` 返回。
    pub(crate) fn remove_disk(
        &self,
        device_id: u32,
        policy: RemovePolicy,
    ) -> Result<Option<Arc<dyn Media>>, String> {
        let Some(session) = self.current() else {
            return Err("session-closing".to_string());
        };
        let Some(disk) = session
            .disks()
            .into_iter()
            .find(|disk| disk.device_id() == device_id)
        else {
            return Ok(None);
        };
        disk.remove(policy).map_err(remove_error_code)
    }

    pub(crate) fn next_event(&self, timeout: Duration) -> Option<Event> {
        self.current()?.next_event(Some(timeout))
    }
}

pub(crate) fn remove_error_code(error: backend_rust::RemoveError) -> String {
    match error {
        backend_rust::RemoveError::SessionClosing => "session-closing".to_string(),
        backend_rust::RemoveError::DiskCreating => "disk-creating".to_string(),
        backend_rust::RemoveError::RemoveFailed(status) => {
            format!("remove-failed(0x{:08X})", status as u32)
        }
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
