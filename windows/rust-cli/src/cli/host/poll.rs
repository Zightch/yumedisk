#[cfg(test)]
use backend_rust::AdoptOutcome;
use backend_rust::ManagedDiskEvent;
use backend_rust::ManagedDiskResponse;
use backend_rust::ManagedSessionNotice;
use backend_rust::ManagedSessionNoticeType;
#[cfg(test)]
use backend_rust::StopSettleOutcome;
#[cfg(test)]
use backend_rust::STOP_ADOPT_TIMEOUT;

use super::mount::close_session_for_cleanup;
use super::types::AppResult;
use super::types::HostManagedDiskEvent;
use super::types::NetworkMountResult;
use super::CliHost;

#[cfg(test)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(in crate::cli) enum AdoptAck {
    Accepted { adopted: u32, remaining: u32 },
    Rejected,
    AckLost,
}

/* 旧的闭包形态保留给 shell 测试注入驱动行为；实际逻辑仍走 BackendRust 的
唯一 settle 实现，宿主不再各写一份 adopt + ack。 */
#[cfg(test)]
pub(in crate::cli) fn adopt_staging_and_ack<A, R>(device_id: u32, adopt: A, report: R) -> AdoptAck
where
    A: FnOnce(u32, std::time::Duration) -> Option<(u32, u32)>,
    R: FnOnce(u32, u32, u32, u32) -> bool,
{
    let outcome = backend_rust::settle_stop_pending_with(
        device_id,
        0,
        STOP_ADOPT_TIMEOUT,
        |device_id, timeout| {
            adopt(device_id, timeout).map(|(accepted, remaining)| {
                (
                    AdoptOutcome {
                        accepted,
                        remaining,
                    },
                    || {},
                )
            })
        },
        |device_id, status, adopted, remaining, _attempt| {
            report(device_id, status, adopted, remaining)
        },
    );

    match outcome {
        StopSettleOutcome::Adopted {
            accepted,
            remaining,
        } => AdoptAck::Accepted {
            adopted: accepted,
            remaining,
        },
        StopSettleOutcome::Rejected => AdoptAck::Rejected,
        StopSettleOutcome::AckLost => AdoptAck::AckLost,
    }
}

impl CliHost {
    pub fn network_mounts(&self) -> Vec<NetworkMountResult> {
        self.network_mounts.network_mounts()
    }

    pub fn apply_network_data_changed(&mut self) -> AppResult<Vec<u32>> {
        self.apply_network_data_changed_with(|host, device_id, error_text| {
            host.context
                .notify_managed_disk_data_changed(device_id, Some(error_text))
        })
    }

    /// 把网络盘 data-changed 通知转给驱动。已卸载的 devid 由
    /// `peek_data_changed_device_ids` 过滤掉；这里只负责通知，不碰缓存。
    pub(in crate::cli) fn apply_network_data_changed_with<N>(
        &mut self,
        mut notify: N,
    ) -> AppResult<Vec<u32>>
    where
        N: FnMut(&mut CliHost, u32, &mut String) -> bool,
    {
        /* 先 peek，成功通知一个才消费一个：某个 devid 失败时，它和后续
           未处理的 devid 都会留在 pending，下一轮继续重试。已成功的 devid
           不再重复通知。 */
        let device_ids = self.network_mounts.peek_data_changed_device_ids();
        let mut changed = Vec::new();
        for device_id in device_ids {
            let mut error_text = String::new();
            if !notify(self, device_id, &mut error_text) {
                if error_text.is_empty() {
                    error_text = "notify-data-changed-failed".to_string();
                }
                return Err(format!(
                    "notify managed disk data changed devid={} failed: {}",
                    device_id, error_text
                ));
            }
            self.network_mounts.consume_data_changed_device(device_id);
            changed.push(device_id);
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

    fn handle_host_response(&mut self, _response: &ManagedDiskResponse) -> AppResult<()> {
        Ok(())
    }

    fn handle_host_disk_event(
        &mut self,
        event: &ManagedDiskEvent,
    ) -> AppResult<HostManagedDiskEvent> {
        /* StopPending 的接管已经在 BackendRust 的 on_event 回调里完成，
           ack 由 AppKernel 在回调返回后统一发给驱动。这里只把事件交给宿主
           展示，不再重复 settle。 */
        Ok(HostManagedDiskEvent { event: *event })
    }

    /* ack 丢失且 devid 释放失败：记录该 devid 已停用，并断开网络会话 /
    共享内存绑定，避免后续读写继续落到已经移交给 media 独立缓冲的 offset。 */
    #[allow(dead_code)]
    fn disable_disk(&mut self, device_id: u32) {
        self.disabled_devices.insert(device_id);
        if let Some(mounted) = self.network_mounts.take(device_id) {
            let _ = close_session_for_cleanup(&mounted.session);
        }
        self.network_mounts.unregister_matrix_session(device_id);
        self.network_mounts.clear_cleanup_mark(device_id);
    }

    #[cfg(test)]
    fn is_devid_disabled(&self, device_id: u32) -> bool {
        self.disabled_devices.contains(&device_id)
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
