use std::ffi::c_void;
use std::sync::Arc;
use std::sync::atomic::Ordering;
use std::sync::mpsc;

use crate::appkernel;
use crate::config;
use crate::error::BackendError;
use crate::types;
use crate::win32;

use super::BackendContext;
use super::callbacks::appkernel_log_callback;
use super::format::{
    append_log_inner, format_status_hex, format_version_be, lifecycle_to_text,
    make_component_version_snapshot,
};
use super::model::{ClosePhase, CommitJob};

/// 关闭所有者守卫：无论 `close_inner` 正常返回还是 panic，都把关闭状态推进
/// 到 `Closed` 并唤醒等待者，避免第二个调用者永远停在 `Closing`。
struct CloseOwnerGuard<'a> {
    context: &'a BackendContext,
}

impl Drop for CloseOwnerGuard<'_> {
    fn drop(&mut self) {
        let gate = &self.context.inner.close_gate;
        let mut phase = gate.phase.lock().expect("close gate poisoned");
        *phase = ClosePhase::Closed;
        gate.finished.notify_all();
    }
}

impl BackendContext {
    pub fn set_session_config(
        &self,
        session_config: types::SessionConfig,
    ) -> Result<(), BackendError> {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session != 0 {
            self.append_log("[backend] ignore session config update while open".to_string());
            return Ok(());
        }

        *self
            .inner
            .session_config
            .lock()
            .expect("session_config poisoned") = session_config;
        Ok(())
    }

    pub fn session_config(&self) -> types::SessionConfig {
        self.inner
            .session_config
            .lock()
            .expect("session_config poisoned")
            .clone()
    }

    pub fn open(&self) -> bool {
        let mut session_guard = self.inner.session.lock().expect("session poisoned");
        if *session_guard != 0 {
            return true;
        }

        self.inner.stop.store(false, Ordering::Relaxed);
        self.inner.closing.store(false, Ordering::SeqCst);
        /* 关闭完成后允许重新 open：把关闭状态机放回 Idle，下一次 close
           重新选一个所有者。 */
        *self
            .inner
            .close_gate
            .phase
            .lock()
            .expect("close gate poisoned") = ClosePhase::Idle;
        *self.inner.open_status.lock().expect("open_status poisoned") =
            appkernel::AK_STATUS_SUCCESS;
        *self
            .inner
            .open_win32_error
            .lock()
            .expect("open_win32_error poisoned") = win32::ERROR_SUCCESS;
        *self
            .inner
            .open_succeeded
            .lock()
            .expect("open_succeeded poisoned") = false;

        let session_config = self.session_config();
        if let Err(error) = config::validate_session_config(&session_config) {
            *self.inner.open_status.lock().expect("open_status poisoned") =
                appkernel::AK_STATUS_INVALID_PARAMETER;
            *self
                .inner
                .open_win32_error
                .lock()
                .expect("open_win32_error poisoned") = win32::ERROR_INVALID_PARAMETER;
            self.append_log(format!(
                "[backend] invalid session config, reason={}",
                error.as_code()
            ));
            return false;
        }

        // SAFETY: CreateEventW with null security and name is valid.
        let stop_event = unsafe { win32::CreateEventW(core::ptr::null(), 1, 0, core::ptr::null()) };
        if stop_event.is_null() {
            *self.inner.open_status.lock().expect("open_status poisoned") =
                appkernel::AK_STATUS_UNSUCCESSFUL;
            *self
                .inner
                .open_win32_error
                .lock()
                .expect("open_win32_error poisoned") = unsafe { win32::GetLastError() };
            let win32_error = *self
                .inner
                .open_win32_error
                .lock()
                .expect("open_win32_error poisoned");
            self.append_log(format!(
                "[backend] create stop event failed, win32={}",
                win32_error
            ));
            return false;
        }
        *self.inner.stop_event.lock().expect("stop_event poisoned") = stop_event as usize;

        let open_params = config::build_ak_open_params(
            &session_config,
            Some(appkernel_log_callback),
            Arc::as_ptr(&self.inner) as *mut c_void,
        );
        let mut session = core::ptr::null_mut();
        // SAFETY: AppKernel open with valid params.
        let status = unsafe { appkernel::AkOpen(&open_params, &mut session) };
        if status != appkernel::AK_STATUS_SUCCESS {
            *self.inner.open_status.lock().expect("open_status poisoned") = status;
            *self
                .inner
                .open_win32_error
                .lock()
                .expect("open_win32_error poisoned") = unsafe { win32::GetLastError() };
            let win32_error = *self
                .inner
                .open_win32_error
                .lock()
                .expect("open_win32_error poisoned");
            self.append_log(format!(
                "[backend] open session failed, status={}, win32={}",
                format_status_hex(status),
                win32_error
            ));
            // SAFETY: cleanup event handle.
            unsafe { win32::CloseHandle(stop_event) };
            *self.inner.stop_event.lock().expect("stop_event poisoned") = 0;
            return false;
        }

        *session_guard = session as usize;
        *self
            .inner
            .open_succeeded
            .lock()
            .expect("open_succeeded poisoned") = true;

        let mut session_state = appkernel::AkSessionState {
            lifecycle: appkernel::AkLifecycleState::Init,
            session_id: 0,
            heartbeat_running: 0,
            transport_ready: 0,
            disk_count: 0,
            appkernel_version_be: 0,
            kmdf_version_be: 0,
            scsi_version_be: 0,
            last_error: 0,
        };
        // SAFETY: valid session query.
        let query_status = unsafe { appkernel::AkQuerySessionState(session, &mut session_state) };
        if query_status == appkernel::AK_STATUS_SUCCESS {
            self.append_log(format!(
                "[backend] session opened, id={}, lifecycle={}, transport={}",
                session_state.session_id,
                lifecycle_to_text(session_state.lifecycle),
                if session_state.transport_ready != 0 {
                    "ready"
                } else {
                    "not-ready"
                }
            ));
            self.append_log(format!(
                "[backend] appkernel={}, kmdf={}, scsi={}",
                format_version_be(session_state.appkernel_version_be),
                format_version_be(session_state.kmdf_version_be),
                format_version_be(session_state.scsi_version_be)
            ));
        } else {
            self.append_log("[backend] session opened".to_string());
        }
        self.append_log(format!(
            "[backend] sessionConfig heartbeatIntervalMs={}, initialResponseQueueCapacity={}, initialSessionNoticeQueueCapacity={}",
            session_config.heartbeat_interval_ms,
            session_config.initial_response_queue_capacity,
            session_config.initial_session_notice_queue_capacity
        ));

        let (commit_sender, commit_receiver) = mpsc::channel::<CommitJob>();
        let commit_inner = Arc::downgrade(&self.inner);
        let commit_thread =
            std::thread::spawn(move || Self::run_commit_loop(commit_inner, commit_receiver));
        *self
            .inner
            .commit_sender
            .lock()
            .expect("commit_sender poisoned") = Some(commit_sender);
        *self
            .inner
            .commit_thread
            .lock()
            .expect("commit_thread poisoned") = Some(commit_thread);

        let thread_inner = Arc::clone(&self.inner);
        let thread = std::thread::spawn(move || Self::run_signal_loop(thread_inner));
        *self
            .inner
            .signal_thread
            .lock()
            .expect("signal_thread poisoned") = Some(thread);
        true
    }

    /// 关闭的唯一入口。第一个调用者成为所有者并推进整条关闭流程；之后
    /// 的调用者在 `CloseGate` 上等待所有者完成，不会重复 join 或提前删盘。
    pub fn close(&self) {
        let gate = &self.inner.close_gate;
        {
            let mut phase = gate.phase.lock().expect("close gate poisoned");
            loop {
                match *phase {
                    ClosePhase::Idle => {
                        *phase = ClosePhase::Closing;
                        break;
                    }
                    ClosePhase::Closing => {
                        phase = gate.finished.wait(phase).expect("close gate poisoned");
                    }
                    ClosePhase::Closed => return,
                }
            }
        }

        let _owner = CloseOwnerGuard { context: self };
        self.close_inner();
    }

    fn close_inner(&self) {
        /* 关闭顺序：先关闸、再排空、最后拆介质。
           1. `closing` 置位后，`stage_write` / `write_target` 不再接受新写，
              已 ack 的写不会再增加；
           2. 停信号线程：它是唯一把 `WriteFinalCommitted` 变成提交任务的地方；
           3. 关提交通道并 join：提交线程把通道里剩下的任务做完；
           4. 移除盘时把仍未拿到提交回执的 staging 记录交给 media，由 media
              的接管路径写回/排队，失败会留日志；之后才析构 media；
           5. 最后才关闭 AppKernel session。 */
        self.inner.closing.store(true, Ordering::SeqCst);
        self.inner.stop.store(true, Ordering::Relaxed);

        let stop_event = *self.inner.stop_event.lock().expect("stop_event poisoned");
        if stop_event != 0 {
            // SAFETY: event handle created by CreateEventW.
            unsafe { win32::SetEvent(stop_event as win32::Handle) };
        }

        if let Some(thread) = self
            .inner
            .signal_thread
            .lock()
            .expect("signal_thread poisoned")
            .take()
        {
            let _ = thread.join();
        }

        // signal 线程已退出，不会再有新的提交；关掉通道让提交线程把剩下的做完。
        self.inner
            .commit_sender
            .lock()
            .expect("commit_sender poisoned")
            .take();
        if let Some(thread) = self
            .inner
            .commit_thread
            .lock()
            .expect("commit_thread poisoned")
            .take()
        {
            let _ = thread.join();
        }

        /* 到这里没有提交线程在跑，staging 里剩下的记录都是已 ack 但没等到
           `WriteFinalCommitted` 的写。移除盘时把它们交给 media，不能先 clear
           掉；这也是最后一个会阻塞的媒体收尾，必须在拆 media 之前完成。 */
        let _ = self.remove_all_managed_disks_internal(true);

        let mut session_guard = self.inner.session.lock().expect("session poisoned");
        if *session_guard != 0 {
            self.append_log("[backend] closing session".to_string());
            // SAFETY: valid session while open.
            unsafe { appkernel::AkClose(*session_guard as *mut appkernel::AkSession) };
            *session_guard = 0;
        }

        self.discard_all_disk_runtime_state();

        let mut stop_event_guard = self.inner.stop_event.lock().expect("stop_event poisoned");
        if *stop_event_guard != 0 {
            // SAFETY: valid handle.
            unsafe { win32::CloseHandle(*stop_event_guard as win32::Handle) };
            *stop_event_guard = 0;
        }
    }

    pub fn append_log(&self, text: String) {
        append_log_inner(&self.inner, text);
    }

    pub(super) fn query_open_session_state(&self) -> Result<appkernel::AkSessionState, String> {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            return Err(String::from("closed"));
        }

        let mut session_state = appkernel::AkSessionState {
            lifecycle: appkernel::AkLifecycleState::Init,
            session_id: 0,
            heartbeat_running: 0,
            transport_ready: 0,
            disk_count: 0,
            appkernel_version_be: 0,
            kmdf_version_be: 0,
            scsi_version_be: 0,
            last_error: 0,
        };
        // SAFETY: valid session query.
        let status = unsafe {
            appkernel::AkQuerySessionState(session as *mut appkernel::AkSession, &mut session_state)
        };
        if status != appkernel::AK_STATUS_SUCCESS {
            return Err(format!("query-failed({})", format_status_hex(status)));
        }

        Ok(session_state)
    }

    pub fn query_session_state_text(&self) -> String {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            if !*self
                .inner
                .open_succeeded
                .lock()
                .expect("open_succeeded poisoned")
            {
                let status = *self.inner.open_status.lock().expect("open_status poisoned");
                return format!("open-failed({})", format_status_hex(status));
            }
            return String::from("closed");
        }

        let session_state = match self.query_open_session_state() {
            Ok(session_state) => session_state,
            Err(error_text) => return error_text,
        };

        format!(
            "session={}, lifecycle={}, transport={}, disks={}",
            session_state.session_id,
            lifecycle_to_text(session_state.lifecycle),
            if session_state.transport_ready != 0 {
                "ready"
            } else {
                "not-ready"
            },
            session_state.disk_count
        )
    }

    pub fn query_component_version_snapshot(&self) -> types::ComponentVersionSnapshot {
        if let Ok(session_state) = self.query_open_session_state() {
            return make_component_version_snapshot(
                session_state.appkernel_version_be,
                session_state.kmdf_version_be,
                session_state.scsi_version_be,
            );
        }

        let mut versions = appkernel::AkComponentVersions {
            appkernel_version_be: 0,
            kmdf_version_be: 0,
            scsi_version_be: 0,
        };
        // SAFETY: output struct points to valid writable memory.
        let _ = unsafe { appkernel::AkQueryComponentVersions(&mut versions) };
        make_component_version_snapshot(
            versions.appkernel_version_be,
            versions.kmdf_version_be,
            versions.scsi_version_be,
        )
    }

    pub fn snapshot_log_lines(&self) -> Vec<String> {
        self.inner
            .log_lines
            .lock()
            .expect("log_lines poisoned")
            .clone()
    }
}
