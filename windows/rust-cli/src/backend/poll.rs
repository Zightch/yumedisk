use std::time::Duration;

use backend_rust::Event;

use super::CliHost;
use super::types::AppResult;
use super::types::NetworkMountResult;

impl CliHost {
    pub fn network_mounts(&self) -> Vec<NetworkMountResult> {
        self.network_mounts.network_mounts()
    }

    pub fn apply_network_data_changed(&self) -> AppResult<Vec<u32>> {
        let _change = self.disk_changes.lock().expect("disk changes");
        self.network_mounts
            .notify_changes(|id| self.context.notify_data_changed(id))
    }

    /// 取一条 BackendRust 事件；会话失效事件在这里登记到诊断。
    pub fn poll_event(&self) -> AppResult<Option<Event>> {
        let event = self.context.next_event(Duration::ZERO);
        if let Some(Event::SessionBroken { status }) = &event {
            crate::diagnostics::record_appkernel_session_broken(*status);
        }
        Ok(event)
    }
}
