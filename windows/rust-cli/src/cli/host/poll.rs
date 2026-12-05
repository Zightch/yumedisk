#[cfg(test)]
use backend_rust::AdoptOutcome;
use backend_rust::ManagedDiskEvent;
use backend_rust::ManagedDiskEventType;
use backend_rust::ManagedDiskResponse;
use backend_rust::ManagedSessionNotice;
use backend_rust::ManagedSessionNoticeType;
use backend_rust::StopSettleOutcome;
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
pub(in crate::cli) fn adopt_staging_and_ack<A, R>(target_id: u32, adopt: A, report: R) -> AdoptAck
where
    A: FnOnce(u32, std::time::Duration) -> Option<(u32, u32)>,
    R: FnOnce(u32, u32, u32, u32) -> bool,
{
    let outcome = backend_rust::settle_stop_pending_with(
        target_id,
        0,
        STOP_ADOPT_TIMEOUT,
        |target_id, timeout| {
            adopt(target_id, timeout).map(|(accepted, remaining)| {
                (
                    AdoptOutcome {
                        accepted,
                        remaining,
                    },
                    || {},
                )
            })
        },
        |target_id, status, adopted, remaining, _attempt| {
            report(target_id, status, adopted, remaining)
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
        self.apply_network_data_changed_with(|host, target_id, error_text| {
            host.context
                .notify_managed_disk_data_changed(target_id, Some(error_text))
        })
    }

    /// 把网络盘 data-changed 通知转给驱动。已卸载的 target 由
    /// `peek_data_changed_target_ids` 过滤掉；这里只负责通知，不碰缓存。
    pub(in crate::cli) fn apply_network_data_changed_with<N>(
        &mut self,
        mut notify: N,
    ) -> AppResult<Vec<u32>>
    where
        N: FnMut(&mut CliHost, u32, &mut String) -> bool,
    {
        /* 先 peek，成功通知一个才消费一个：某个 target 失败时，它和后续
           未处理的 target 都会留在 pending，下一轮继续重试。已成功的 target
           不再重复通知。 */
        let target_ids = self.network_mounts.peek_data_changed_target_ids();
        let mut changed = Vec::new();
        for target_id in target_ids {
            let mut error_text = String::new();
            if !notify(self, target_id, &mut error_text) {
                if error_text.is_empty() {
                    error_text = "notify-data-changed-failed".to_string();
                }
                return Err(format!(
                    "notify managed disk data changed target={} failed: {}",
                    target_id, error_text
                ));
            }
            self.network_mounts.consume_data_changed_target(target_id);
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

    fn handle_host_response(&mut self, _response: &ManagedDiskResponse) -> AppResult<()> {
        Ok(())
    }

    fn handle_host_disk_event(
        &mut self,
        event: &ManagedDiskEvent,
    ) -> AppResult<HostManagedDiskEvent> {
        if event.event_type == ManagedDiskEventType::StopPending {
            self.handle_stop_pending(event.target_id, event.attempt)?;
        }
        Ok(HostManagedDiskEvent { event: *event })
    }

    /* 接管失败不返回错误：事件循环要继续处理后续事件。接管失败时只回非零
    ack，target 和设备保持原状；接管成功但 ack 丢失时，记录已经在 media 里，
    target 必须释放，盘不能继续用。释放也失败时必须停用该盘并上报错误。 */
    fn handle_stop_pending(&mut self, target_id: u32, attempt: u32) -> AppResult<()> {
        let outcome = self
            .context
            .settle_stop_pending(target_id, attempt, STOP_ADOPT_TIMEOUT);
        self.apply_stop_pending_outcome(target_id, outcome)
    }

    fn apply_stop_pending_outcome(
        &mut self,
        target_id: u32,
        outcome: StopSettleOutcome,
    ) -> AppResult<()> {
        match outcome {
            StopSettleOutcome::Adopted {
                accepted,
                remaining,
            } => {
                eprintln!(
                    "notice: stop-pending target={}, adopted={}, remaining={}",
                    target_id, accepted, remaining
                );
                if let Err(error) = self.remove_disk(target_id) {
                    eprintln!(
                        "error: release-target-after-adopt target={} failed: {}",
                        target_id, error
                    );
                }
                Ok(())
            }
            StopSettleOutcome::Rejected => {
                eprintln!(
                    "error: stop-pending target={} failed, device kept",
                    target_id
                );
                Ok(())
            }
            StopSettleOutcome::AckLost => {
                eprintln!(
                    "error: stop-pending target={} ack lost, releasing target",
                    target_id
                );
                match self.remove_disk(target_id) {
                    Ok(()) => Ok(()),
                    Err(error) => {
                        self.disable_disk(target_id);
                        Err(format!(
                            "stop-pending target={} ack lost and release failed: {}; disk disabled",
                            target_id, error
                        ))
                    }
                }
            }
        }
    }

    /* ack 丢失且 target 释放失败：记录该 target 已停用，并断开网络会话 /
    共享内存绑定，避免后续读写继续落到已经移交给 media 独立缓冲的 offset。 */
    fn disable_disk(&mut self, target_id: u32) {
        self.disabled_targets.insert(target_id);
        if let Some(mounted) = self.network_mounts.take(target_id) {
            let _ = close_session_for_cleanup(&mounted.session);
        }
        self.network_mounts.unregister_matrix_session(target_id);
        self.network_mounts.clear_cleanup_mark(target_id);
    }

    #[cfg(test)]
    fn is_target_disabled(&self, target_id: u32) -> bool {
        self.disabled_targets.contains(&target_id)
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

#[cfg(test)]
mod tests {
    use backend_rust::BackendContext;
    use backend_rust::StopSettleOutcome;
    use network_core::config::NetworkRuntimeConfig;

    use super::CliHost;
    use crate::diagnostics::SnapshotRegistrations;
    use host_media::NetworkCacheDefaults;

    fn test_host() -> CliHost {
        CliHost {
            context: std::sync::Arc::new(BackendContext::new()),
            network_mounts: super::super::mount::NetworkMountRegistry::default(),
            network_cache_defaults: NetworkCacheDefaults::default(),
            network_runtime_config: NetworkRuntimeConfig::default(),
            disabled_targets: std::collections::BTreeSet::new(),
            disk_capture: std::sync::Arc::new(super::super::capture::DiskCapture::default()),
            _diagnostic_registrations: SnapshotRegistrations::default(),
        }
    }

    #[test]
    fn lost_ack_remove_failure_disables_target() {
        let mut host = test_host();

        /* 没有打开的 session，remove 必定失败；AckLost 路径必须停用并上报。 */
        let error = host
            .apply_stop_pending_outcome(7, StopSettleOutcome::AckLost)
            .expect_err("lost-ack release failure should be reported");

        assert!(error.contains("release failed"));
        assert!(host.is_target_disabled(7));
    }

    #[test]
    fn rejected_removal_keeps_target_enabled() {
        let mut host = test_host();

        host.apply_stop_pending_outcome(8, StopSettleOutcome::Rejected)
            .expect("rejected settle should not be fatal");

        assert!(!host.is_target_disabled(8));
    }
}
