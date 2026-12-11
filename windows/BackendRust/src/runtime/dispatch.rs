use std::mem::ManuallyDrop;
use std::sync::atomic::Ordering;
use std::sync::mpsc;
use std::sync::{Arc, RwLock, Weak};

use crate::appkernel;
use crate::types;
use crate::win32;

use super::BackendContext;
use super::format::{
    append_log_inner, format_status_hex, map_disk_event_type, map_disk_response_type,
    map_session_notice_type,
};
use super::model::{CommitJob, DiskRuntime, Inner};
use super::staging::{commit_disk_runtime_staging, reject_disk_runtime_staging};

impl BackendContext {
    pub(super) fn handle_appkernel_response(&self, response_record: &appkernel::AkResponse) {
        let target_id = response_record.client_token;
        let Some(disk_runtime) = self.find_disk_runtime(target_id) else {
            return;
        };
        self.enqueue_disk_response(response_record, target_id);

        match response_record.response_type {
            appkernel::AkResponseType::DiskOnline => {}
            appkernel::AkResponseType::WriteFinalCommitted => {
                self.enqueue_commit(disk_runtime, response_record);
            }
            appkernel::AkResponseType::WriteFinalRejected => {
                reject_disk_runtime_staging(&disk_runtime, response_record.event_id);
            }
            appkernel::AkResponseType::DiskRemoved => {}
        }
    }

    pub(super) fn enqueue_commit(
        &self,
        runtime: Arc<RwLock<DiskRuntime>>,
        response_record: &appkernel::AkResponse,
    ) {
        let job = CommitJob {
            runtime,
            target_id: response_record.client_token,
            event_id: response_record.event_id,
        };
        let sender = self
            .inner
            .commit_sender
            .lock()
            .expect("commit_sender poisoned");
        let unsent = match sender.as_ref() {
            Some(channel) => match channel.send(job) {
                Ok(()) => None,
                Err(mpsc::SendError(job)) => Some(job),
            },
            None => Some(job),
        };
        drop(sender);

        if let Some(job) = unsent {
            if !commit_disk_runtime_staging(&job.runtime, job.event_id) {
                self.append_log(format!(
                    "[backend] commit write failed, target={}, event={}",
                    job.target_id, job.event_id
                ));
            }
        }
    }

    pub(super) fn handle_appkernel_session_notice(
        &self,
        notice_record: &appkernel::AkSessionNotice,
    ) {
        self.enqueue_session_notice(notice_record);

        match notice_record.notice_type {
            appkernel::AkSessionNoticeType::Broken => {
                self.append_log(format!(
                    "[backend] session broken, status={}",
                    format_status_hex(notice_record.status)
                ));
                self.inner.stop.store(true, Ordering::Relaxed);
                let stop_event = *self.inner.stop_event.lock().expect("stop_event poisoned");
                if stop_event != 0 {
                    // SAFETY: event handle created by CreateEventW.
                    unsafe { win32::SetEvent(stop_event as win32::Handle) };
                }
            }
        }
    }

    pub(super) fn enqueue_disk_response(
        &self,
        response_record: &appkernel::AkResponse,
        target_id: u32,
    ) {
        let response = types::ManagedDiskResponse {
            response_type: map_disk_response_type(response_record.response_type),
            target_id,
            disk_runtime_id: response_record.disk_runtime_id,
            event_id: response_record.event_id,
            total_seq: response_record.total_seq,
            flags: response_record.flags,
            status: response_record.status,
        };
        self.inner
            .disk_responses
            .lock()
            .expect("disk_responses poisoned")
            .push_back(response);
    }

    pub(super) fn enqueue_disk_event(
        &self,
        event_record: &appkernel::AkDiskEvent,
        target_id: u32,
    ) {
        let event = types::ManagedDiskEvent {
            event_type: map_disk_event_type(event_record.event_type),
            target_id,
            disk_runtime_id: event_record.disk_runtime_id,
            flags: event_record.flags,
            attempt: event_record.flags,
            status: event_record.status,
        };
        self.inner
            .disk_events
            .lock()
            .expect("disk_events poisoned")
            .push_back(event);
    }

    pub(super) fn enqueue_session_notice(&self, notice_record: &appkernel::AkSessionNotice) {
        let notice = types::ManagedSessionNotice {
            notice_type: map_session_notice_type(notice_record.notice_type),
            flags: notice_record.flags,
            status: notice_record.status,
        };
        self.inner
            .session_notices
            .lock()
            .expect("session_notices poisoned")
            .push_back(notice);
    }

    pub(super) fn signal_stop(&self, log_message: String) {
        self.append_log(log_message);
        self.inner.stop.store(true, Ordering::Relaxed);
        let stop_event = *self.inner.stop_event.lock().expect("stop_event poisoned");
        if stop_event != 0 {
            // SAFETY: event handle created by CreateEventW.
            unsafe { win32::SetEvent(stop_event as win32::Handle) };
        }
    }
}

impl BackendContext {
    /* 常驻信令循环，每轮批量推进一次当前可见工作：
    收完响应队列 -> 收完会话通知队列 -> 两条队列都空时才阻塞等待。
    响应队列的等待事件由 `AkResponseQueuePush` 入队时 `SetEvent`，
    出队到空时 `ResetEvent`，所以空闲等待不会丢唤醒：只要在等待前已有新响应，
    事件保持置位，`AkWaitResponse` 立即返回。等待本身只作为空闲上限，
    不再是每轮固定付出的 100 ms 轮询。 */
    pub(super) fn run_signal_loop(inner: Arc<Inner>) {
        let context = ManuallyDrop::new(Self { inner });

        'signal: loop {
            if context.inner.stop.load(Ordering::Relaxed) {
                break;
            }

            let session = *context.inner.session.lock().expect("session poisoned");
            if session == 0 {
                break;
            }

            let mut progressed = false;

            loop {
                let mut response_record = appkernel::AkResponse {
                    response_type: appkernel::AkResponseType::DiskOnline,
                    disk_handle: 0,
                    client_token: 0,
                    disk_runtime_id: 0,
                    event_id: 0,
                    total_seq: 0,
                    flags: 0,
                    status: 0,
                };

                // SAFETY: valid session while open.
                let response_status = unsafe {
                    appkernel::AkPollResponse(
                        session as appkernel::AkSessionHandle,
                        &mut response_record,
                    )
                };
                if response_status == appkernel::AK_STATUS_SUCCESS {
                    context.handle_appkernel_response(&response_record);
                    progressed = true;
                    continue;
                }
                if response_status == appkernel::AK_STATUS_NOT_FOUND {
                    /* 会话已被 close/retire：消费线程干净退出，不当作故障。 */
                    break 'signal;
                }
                if response_status != appkernel::AK_STATUS_NO_MORE_ENTRIES {
                    context.signal_stop(format!(
                        "[backend] response loop failed, status={}",
                        format_status_hex(response_status)
                    ));
                    break 'signal;
                }
                break;
            }

            loop {
                let mut notice_record = appkernel::AkSessionNotice {
                    notice_type: appkernel::AkSessionNoticeType::Broken,
                    flags: 0,
                    status: 0,
                };
                // SAFETY: valid session while open.
                let notice_status = unsafe {
                    appkernel::AkPollSessionNotice(
                        session as appkernel::AkSessionHandle,
                        &mut notice_record,
                    )
                };
                if notice_status == appkernel::AK_STATUS_SUCCESS {
                    context.handle_appkernel_session_notice(&notice_record);
                    progressed = true;
                    continue;
                }
                if notice_status == appkernel::AK_STATUS_NOT_FOUND {
                    /* 会话已关闭：消费线程干净退出。 */
                    break 'signal;
                }
                if notice_status != appkernel::AK_STATUS_NO_MORE_ENTRIES {
                    context.signal_stop(format!(
                        "[backend] session notice loop failed, status={}",
                        format_status_hex(notice_status)
                    ));
                    break 'signal;
                }
                break;
            }

            if progressed || context.inner.stop.load(Ordering::Relaxed) {
                continue;
            }

            let mut response_record = appkernel::AkResponse {
                response_type: appkernel::AkResponseType::DiskOnline,
                disk_handle: 0,
                client_token: 0,
                disk_runtime_id: 0,
                event_id: 0,
                total_seq: 0,
                flags: 0,
                status: 0,
            };
            // SAFETY: valid session while open.
            let wait_status = unsafe {
                appkernel::AkWaitResponse(
                    session as appkernel::AkSessionHandle,
                    types::EVENT_WAIT_POLL_MS,
                    &mut response_record,
                )
            };
            if wait_status == appkernel::AK_STATUS_SUCCESS {
                context.handle_appkernel_response(&response_record);
                continue;
            }
            if wait_status == appkernel::AK_STATUS_NOT_FOUND {
                /* 会话已关闭：宿主消费线程干净退出。 */
                break;
            }
            if wait_status == appkernel::AK_STATUS_TIMEOUT
                || wait_status == appkernel::AK_STATUS_NO_MORE_ENTRIES
                || wait_status == appkernel::AK_STATUS_DEVICE_NOT_READY
            {
                continue;
            }

            context.signal_stop(format!(
                "[backend] response wait failed, status={}",
                format_status_hex(wait_status)
            ));
            break;
        }
    }

    /* 唯一的提交线程：按响应到达顺序把 staging 记录拷进媒体。
    signal 线程只负责排空响应/通知队列，两边不再互相排队。
    通道关闭（close 里 drop sender）后把队列里剩下的提交做完再退出。 */
    pub(super) fn run_commit_loop(inner: Weak<Inner>, receiver: mpsc::Receiver<CommitJob>) {
        while let Ok(job) = receiver.recv() {
            if commit_disk_runtime_staging(&job.runtime, job.event_id) {
                continue;
            }
            if let Some(inner) = inner.upgrade() {
                append_log_inner(
                    &inner,
                    format!(
                        "[backend] commit write failed, target={}, event={}",
                        job.target_id, job.event_id
                    ),
                );
            }
        }
    }
}

impl BackendContext {
    pub fn poll_managed_disk_response(&self) -> Option<types::ManagedDiskResponse> {
        self.inner
            .disk_responses
            .lock()
            .expect("disk_responses poisoned")
            .pop_front()
    }

    pub fn poll_managed_disk_event(&self) -> Option<types::ManagedDiskEvent> {
        self.inner
            .disk_events
            .lock()
            .expect("disk_events poisoned")
            .pop_front()
    }

    pub fn poll_managed_session_notice(&self) -> Option<types::ManagedSessionNotice> {
        self.inner
            .session_notices
            .lock()
            .expect("session_notices poisoned")
            .pop_front()
    }

    pub fn snapshot_managed_disks(&self) -> Vec<types::ManagedDiskSnapshot> {
        self.snapshot_disk_runtimes()
            .into_iter()
            .map(|runtime| self.make_managed_disk_snapshot(&runtime))
            .collect()
    }

    pub fn query_backend_stats(
        &self,
        out_stats: &mut types::BackendStatsSnapshot,
        out_error_text: Option<&mut String>,
    ) -> bool {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("session-not-open");
            }
            return false;
        }

        let mut session_stats = appkernel::AkSessionStats::default();
        // SAFETY: valid session query.
        let status = unsafe {
            appkernel::AkQuerySessionStats(session as appkernel::AkSessionHandle, &mut session_stats)
        };
        if status != appkernel::AK_STATUS_SUCCESS {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = format_status_hex(status);
            }
            return false;
        }

        out_stats.heartbeat_sent = session_stats.heartbeat_sent;
        out_stats.command_failures = session_stats.command_failures;
        out_stats.protocol_failures = session_stats.protocol_failures;
        out_stats.responses_queued = session_stats.responses_queued;
        out_stats.responses_dropped = session_stats.responses_dropped;
        out_stats.session_notices_queued = session_stats.session_notices_queued;
        out_stats.session_notices_dropped = session_stats.session_notices_dropped;
        out_stats.disk_count = self.snapshot_disk_runtimes().len() as u64;
        true
    }

    pub fn query_debug_snapshot(
        &self,
        out_snapshot: &mut types::DebugSnapshot,
        out_error_text: Option<&mut String>,
    ) -> bool {
        out_snapshot.session_state_text = self.query_session_state_text();
        out_snapshot.disks = self.snapshot_managed_disks();
        self.query_backend_stats(&mut out_snapshot.stats, out_error_text)
    }
}
