use std::time::Duration;

use backend_rust::ManagedDiskEvent;
use backend_rust::ManagedDiskEventType;
use backend_rust::ManagedDiskResponse;
use backend_rust::ManagedDiskResponseType;
use backend_rust::ManagedSessionNotice;
use backend_rust::ManagedSessionNoticeType;

use crate::cli::local::SharedMemorySnapshot;

use super::CliHost;
use super::types::AppResult;
use super::types::HostManagedDiskEvent;
use super::types::NetworkMountResult;

/* 驱动在系统弹出时进入 3 秒接管等待，超时按弹出失败处理。 */
const ADOPT_TIMEOUT: Duration = Duration::from_secs(3);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(in crate::cli) enum AdoptAck {
    Accepted { adopted: u32, remaining: u32 },
    Rejected,
    AckLost,
}

/* 系统弹出路径的顺序：先把 staging 移交给 media，再回 ack；两者都成功才算
接管完成。接管失败时回非零状态，驱动保留设备，target 继续存在。接管成功
但 ack 没送到时，记录已经在 media 里，target 不能再留。 */
pub(in crate::cli) fn adopt_staging_and_ack<A, R>(target_id: u32, adopt: A, report: R) -> AdoptAck
where
    A: FnOnce(u32, Duration) -> Option<(u32, u32)>,
    R: FnOnce(u32, u32, u32, u32) -> bool,
{
    let outcome = adopt(target_id, ADOPT_TIMEOUT);
    let (status, adopted, remaining, adopted_ok) = match outcome {
        Some((adopted, remaining)) => (0u32, adopted, remaining, true),
        None => (1u32, 0, 0, false),
    };
    let acknowledged = report(target_id, status, adopted, remaining);
    if !adopted_ok {
        AdoptAck::Rejected
    } else if acknowledged {
        AdoptAck::Accepted { adopted, remaining }
    } else {
        AdoptAck::AckLost
    }
}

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
        if event.event_type == ManagedDiskEventType::StopPending {
            self.handle_stop_pending(event.target_id, event.attempt);
        }
        Ok(HostManagedDiskEvent {
            event: *event,
            preserved_smid: None,
        })
    }

    /* 接管失败不返回错误：事件循环要继续处理后续事件。接管失败时只回非零
    ack，target 和设备保持原状；接管成功但 ack 丢失时，记录已经在 media 里，
    target 必须释放，盘不能继续用。 */
    fn handle_stop_pending(&mut self, target_id: u32, attempt: u32) {
        let ack = {
            let context = &self.context;
            adopt_staging_and_ack(
                target_id,
                |target_id, timeout| {
                    context
                        .adopt_managed_disk_staging(target_id, timeout)
                        .map(|outcome| (outcome.accepted, outcome.remaining))
                },
                |target_id, status, adopted, remaining| {
                    context.report_managed_disk_staging_adopted(
                        target_id,
                        status,
                        adopted,
                        remaining,
                        attempt,
                    )
                },
            )
        };

        match ack {
            AdoptAck::Accepted { adopted, remaining } => {
                eprintln!(
                    "notice: stop-pending target={}, adopted={}, remaining={}",
                    target_id, adopted, remaining
                );
                if let Err(error) = self.remove_disk(target_id) {
                    eprintln!(
                        "error: release-target-after-adopt target={} failed: {}",
                        target_id, error
                    );
                }
            }
            AdoptAck::Rejected => {
                eprintln!(
                    "error: stop-pending target={} failed, device kept",
                    target_id
                );
            }
            AdoptAck::AckLost => {
                eprintln!(
                    "error: stop-pending target={} ack lost, releasing target",
                    target_id
                );
                if let Err(error) = self.remove_disk(target_id) {
                    eprintln!(
                        "error: release-target-after-lost-ack target={} failed: {}",
                        target_id, error
                    );
                }
            }
        }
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
