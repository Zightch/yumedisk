use backend_rust::ManagedDiskEvent;
use backend_rust::ManagedDiskResponse;
use backend_rust::ManagedDiskResponseType;
use backend_rust::ManagedSessionNotice;
use backend_rust::ManagedSessionNoticeType;

use crate::cli::local::SharedMemorySnapshot;

use super::CliHost;
use super::types::AppResult;
use super::types::HostManagedDiskEvent;
use super::types::NetworkMountResult;

impl CliHost {
    pub fn network_mounts(&self) -> Vec<NetworkMountResult> {
        self.network_mounts.network_mounts()
    }

    pub fn apply_network_data_changed(&mut self) -> AppResult<Vec<u32>> {
        let target_ids = self.network_mounts.take_data_changed_target_ids();
        let mut changed = Vec::new();
        for target_id in target_ids {
            let mut error_text = String::new();
            if !self
                .context
                .notify_managed_disk_data_changed(target_id, Some(&mut error_text))
            {
                if error_text.is_empty() {
                    error_text = "notify-data-changed-failed".to_string();
                }
                return Err(format!(
                    "notify managed disk data changed target={} failed: {}",
                    target_id, error_text
                ));
            }
            changed.push(target_id);
        }
        Ok(changed)
    }

    pub fn poll_managed_disk_response(&mut self) -> AppResult<Option<ManagedDiskResponse>> {
        let response = self.context.poll_managed_disk_response();
        if let Some(response) = response {
            self.handle_host_response(&response)?;
            return Ok(Some(response));
        }
        Ok(None)
    }

    pub fn poll_managed_disk_event(&mut self) -> AppResult<Option<HostManagedDiskEvent>> {
        let event = self.context.poll_managed_disk_event();
        if let Some(event) = event {
            let notice = self.handle_host_disk_event(&event)?;
            return Ok(Some(notice));
        }
        Ok(None)
    }

    pub fn poll_managed_session_notice(&mut self) -> AppResult<Option<ManagedSessionNotice>> {
        let notice = self.context.poll_managed_session_notice();
        if let Some(notice) = notice {
            self.handle_host_session_notice(&notice)?;
            return Ok(Some(notice));
        }
        Ok(None)
    }

    pub fn snapshot_shared_memory(&self) -> Vec<SharedMemorySnapshot> {
        self.shared_memory.snapshots()
    }

    pub fn debug_read_target_bytes(
        &self,
        target_id: u32,
        offset: u64,
        length: usize,
    ) -> AppResult<Vec<u8>> {
        self.shared_memory
            .read_bound_target_bytes(target_id, offset, length)
    }

    pub fn debug_write_target_bytes(
        &self,
        target_id: u32,
        offset: u64,
        data: &[u8],
    ) -> AppResult<()> {
        self.shared_memory
            .write_bound_target_bytes(target_id, offset, data)
    }

    fn handle_host_response(&mut self, response: &ManagedDiskResponse) -> AppResult<()> {
        match response.response_type {
            ManagedDiskResponseType::DiskRemoved => {
                self.shared_memory.unbind_target(response.target_id, false);
                return Ok(());
            }
            ManagedDiskResponseType::WriteFinalCommitted => {}
            _ => return Ok(()),
        }
        let Some((_smid, siblings)) = self.shared_memory.sibling_targets(response.target_id) else {
            return Ok(());
        };
        let mut first_error = None;
        for target_id in siblings {
            let mut error_text = String::new();
            if !self
                .context
                .notify_managed_disk_data_changed(target_id, Some(&mut error_text))
            {
                if error_text.is_empty() {
                    error_text = "notify-data-changed-failed".to_string();
                }
                if first_error.is_none() {
                    first_error = Some(format!(
                        "notify sibling target={} from target={} failed: {}",
                        target_id, response.target_id, error_text
                    ));
                }
            }
        }
        match first_error {
            Some(error) => Err(error),
            None => Ok(()),
        }
    }

    fn handle_host_disk_event(
        &mut self,
        event: &ManagedDiskEvent,
    ) -> AppResult<HostManagedDiskEvent> {
        Ok(HostManagedDiskEvent {
            event: *event,
            preserved_smid: None,
        })
    }

    fn handle_host_session_notice(&mut self, notice: &ManagedSessionNotice) -> AppResult<()> {
        match notice.notice_type {
            ManagedSessionNoticeType::Broken => {
                crate::diagnostics::record_appkernel_session_broken(notice.status);
                Ok(())
            }
        }
    }
}
