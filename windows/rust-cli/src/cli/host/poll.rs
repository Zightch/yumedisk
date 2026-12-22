use std::time::Duration;

use backend_rust::Event;

use super::mount::close_session_for_cleanup;
use super::types::AppResult;
use super::types::NetworkMountResult;
use super::CliHost;

impl CliHost {
    pub fn network_mounts(&self) -> Vec<NetworkMountResult> {
        self.network_mounts.network_mounts()
    }

    pub fn apply_network_data_changed(&mut self) -> AppResult<Vec<u32>> {
        self.apply_network_data_changed_with(|host, device_id, error_text| {
            match host.context.notify_data_changed(device_id) {
                Ok(()) => true,
                Err(error) => {
                    *error_text = error;
                    false
                }
            }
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

    /// 取一条 BackendRust 事件；会话失效事件在这里登记到诊断。
    pub fn poll_event(&mut self) -> AppResult<Option<Event>> {
        let event = self.context.next_event(Duration::ZERO);
        if let Some(Event::SessionBroken { status }) = &event {
            crate::diagnostics::record_appkernel_session_broken(*status);
        }
        Ok(event)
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
}
