//! Disk identity, AK binding, lifecycle and reversible stop preparation.

use std::collections::VecDeque;
use std::ffi::c_void;
use std::sync::{Arc, Condvar, Mutex, MutexGuard, Weak};
use std::thread::JoinHandle;

mod access;
mod commit;
mod io;
pub(crate) mod staging;
mod teardown;
use crate::appkernel::{
    AK_STATUS_DEVICE_NOT_READY, AK_STATUS_NOT_FOUND, AK_STATUS_SUCCESS, AK_STATUS_UNSUCCESSFUL,
    AkEventResult, AkStatus,
};
use crate::error::{NotifyError, RemoveError};
use crate::device::{DiskAccess, DiskCallbacks};
use crate::session::SessionInner;
use crate::types::{Disk, DiskParams, DiskSnapshot, Event, RemovePolicy};
use byteio::{ByteIo, Status as ByteIoStatus};
use access::MediaAccess;
use commit::CommitJob;
use staging::StagingSet;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum DiskLifecycle {
    Creating,
    // DeviceRemoved can arrive inside AkCreateDisk. Do not publish its returned handle.
    CreatingDetached,
    Running(u32),
    // Removal keeps a single owner even when DeviceRemoved retires the handle.
    Removing(Option<u32>),
    Detached,
    Closed,
}

impl DiskLifecycle {
    pub(crate) fn creating(self) -> bool {
        matches!(self, Self::Creating | Self::CreatingDetached)
    }

    fn live(self) -> bool {
        matches!(self, Self::Creating | Self::Running(_))
    }

    pub(crate) fn running(self) -> bool {
        matches!(self, Self::Running(_))
    }

    pub(crate) fn handle(self) -> Option<u32> {
        match self {
            Self::Running(h) | Self::Removing(Some(h)) => Some(h),
            _ => None,
        }
    }

    fn detach_pending(self) -> bool {
        matches!(self, Self::Removing(Some(_)))
    }

    fn detach(self) -> Self {
        match self {
            Self::Creating => Self::CreatingDetached,
            Self::Running(_) => Self::Detached,
            Self::Removing(_) => Self::Removing(None),
            other => other,
        }
    }

    fn text(self) -> &'static str {
        match self {
            Self::Creating => "creating",
            Self::Running(_) => "running",
            Self::Removing(_) => "removing",
            Self::CreatingDetached | Self::Detached | Self::Closed => "closed",
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum StopState {
    Live,
    Prepared { attempt: u32 },
}

pub(crate) struct DiskState {
    pub(crate) lifecycle: DiskLifecycle,
    stop: StopState,
    access: MediaAccess,
    pub(crate) staging: StagingSet,
    pub(crate) slot_pool: Vec<Box<[u8]>>,
    pub(crate) commit_thread: Option<JoinHandle<()>>,
    commit_jobs: VecDeque<CommitJob>,
    commit_exit: bool,
}

impl DiskState {
    fn matches_stop(&self, attempt: u32) -> bool {
        self.lifecycle.live() && self.stop == StopState::Prepared { attempt }
    }

    fn tearing_down(&self) -> bool {
        matches!(
            self.lifecycle,
            DiskLifecycle::Removing(_) | DiskLifecycle::Closed
        )
    }
}

pub(crate) enum StoredAccess {
    Slot(Arc<dyn ByteIo>),
    Page,
}

pub(crate) struct DiskInner {
    self_weak: Weak<DiskInner>,
    pub(crate) session: Weak<SessionInner>,
    pub(crate) device_id: u32,
    pub(crate) params: DiskParams,
    pub(crate) access: StoredAccess,
    pub(crate) callbacks: Arc<dyn DiskCallbacks>,
    pub(crate) size_bytes: u64,
    pub(crate) direct_target_supported: bool,
    pub(crate) state: Mutex<DiskState>,
    state_cv: Condvar,
}

pub(crate) fn lock_state(disk: &DiskInner) -> MutexGuard<'_, DiskState> {
    disk.state.lock().unwrap_or_else(|e| e.into_inner())
}

pub(crate) fn new_disk(
    session: Weak<SessionInner>,
    device_id: u32,
    params: DiskParams,
    access: DiskAccess,
    callbacks: Arc<dyn DiskCallbacks>,
) -> Arc<DiskInner> {
    let size_bytes = access.size_bytes();
    let (stored, direct_target_supported) = match access {
        DiskAccess::Slot(io) => {
            let direct = callbacks.target_ptr(0, 1).is_some();
            (StoredAccess::Slot(io), direct)
        }
        DiskAccess::Page(_) => (StoredAccess::Page, false),
    };
    let staging = StagingSet::new(params.queue_depth);
    Arc::new_cyclic(|weak| DiskInner {
        self_weak: weak.clone(),
        session,
        device_id,
        params,
        access: stored,
        callbacks,
        size_bytes,
        direct_target_supported,
        state: Mutex::new(DiskState {
            lifecycle: DiskLifecycle::Creating,
            stop: StopState::Live,
            access: MediaAccess::default(),
            staging,
            slot_pool: Vec::new(),
            commit_thread: None,
            commit_jobs: VecDeque::new(),
            commit_exit: false,
        }),
        state_cv: Condvar::new(),
    })
}

impl DiskInner {
    pub(crate) fn device_id(&self) -> u32 {
        self.device_id
    }

    pub(crate) fn arc(&self) -> Option<Arc<DiskInner>> {
        self.self_weak.upgrade()
    }

    fn build_disk(&self) -> Option<Disk> {
        self.arc().map(|inner| Disk { inner })
    }

    fn session_arc(&self) -> Option<Arc<SessionInner>> {
        self.session.upgrade()
    }

    pub(crate) fn mark_created(&self, handle: u32) {
        let mut state = lock_state(self);
        state.lifecycle = match state.lifecycle {
            DiskLifecycle::Creating => DiskLifecycle::Running(handle),
            DiskLifecycle::CreatingDetached => DiskLifecycle::Detached,
            _ => return,
        };
        self.state_cv.notify_all();
    }

    pub(crate) fn mark_create_failed(&self) {
        let mut state = lock_state(self);
        state.lifecycle = DiskLifecycle::Closed;
        self.state_cv.notify_all();
        drop(state);
        self.shutdown_commit_thread();
    }

    pub(crate) fn accepts_new_writes_locked(&self, state: &DiskState) -> bool {
        if !state.lifecycle.live() || state.stop != StopState::Live {
            return false;
        }
        self.session_arc()
            .is_some_and(|session| session.accepts_new_io())
    }

    pub(crate) fn size_bytes(&self) -> u64 {
        self.size_bytes
    }

    pub(crate) fn is_page(&self) -> bool {
        matches!(self.access, StoredAccess::Page)
    }

    pub(crate) fn read_storage(&self, offset: u64, buffer: &mut [u8]) -> Result<(), ByteIoStatus> {
        match &self.access {
            StoredAccess::Slot(io) => io.read_at(offset, buffer),
            StoredAccess::Page => Err(ByteIoStatus::Unsupported),
        }
    }

    pub(crate) fn write_storage(&self, offset: u64, data: &[u8]) -> Result<(), ByteIoStatus> {
        match &self.access {
            StoredAccess::Slot(io) => io.write_at(offset, data),
            StoredAccess::Page => Err(ByteIoStatus::Unsupported),
        }
    }

    pub(crate) fn snapshot(&self) -> DiskSnapshot {
        let cache_busy = self.callbacks.cache_busy();
        let disk_size_bytes = self.size_bytes;
        let state = lock_state(self);
        let lifecycle_text = state.lifecycle.text().to_owned();
        let online = state.lifecycle.running();
        let disk_handle = state.lifecycle.handle().unwrap_or_default();
        DiskSnapshot {
            device_id: self.device_id,
            disk_handle,
            disk_size_bytes,
            sector_size: self.params.sector_size,
            read_only: self.params.read_only,
            cache_busy,
            pending_write_fragments: state.staging.pending_fragments() as u32,
            lifecycle_text,
            online,
        }
    }

    pub(crate) fn wake_waiters(&self) {
        let _state = lock_state(self);
        self.state_cv.notify_all();
    }

    fn wait_state<'a>(&self, state: MutexGuard<'a, DiskState>) -> MutexGuard<'a, DiskState> {
        self.state_cv.wait(state).unwrap_or_else(|e| e.into_inner())
    }

    // ---- events ----

    pub(crate) fn handle_device_removed(&self) -> AkEventResult {
        {
            let mut state = lock_state(self);
            state.lifecycle = state.lifecycle.detach();
            state.stop = StopState::Live;
            self.state_cv.notify_all();
        }
        if let (Some(disk), Some(session)) = (self.build_disk(), self.session_arc()) {
            session.enqueue_event(Event::DeviceRemoved { disk });
        }
        AkEventResult::Handled
    }

    pub(crate) fn handle_stop_request(&self, attempt: u32) -> AkEventResult {
        let session = self.session_arc();
        let result = {
            let mut state = lock_state(self);
            if !state.lifecycle.live() {
                AkEventResult::NotHandled
            } else if session
                .as_ref()
                .is_none_or(|session| !session.is_open() || session.is_broken())
            {
                AkEventResult::Failed
            } else {
                state.stop = StopState::Prepared { attempt };
                self.state_cv.notify_all();
                AkEventResult::Handled
            }
        };
        /* 事件只在本次准备被接受（Handled）后投递；被拒绝时上层无需看到 StopRequest。 */
        if result == AkEventResult::Handled
            && let (Some(disk), Some(session)) = (self.build_disk(), session)
        {
            session.enqueue_event(Event::StopRequest { disk, attempt });
        }
        result
    }

    pub(crate) fn handle_stop_result(&self, attempt: u32, status: AkStatus) -> AkEventResult {
        let Some(inner) = self.arc() else {
            return AkEventResult::Handled;
        };
        let state = lock_state(self);
        if !state.matches_stop(attempt) || state.commit_exit {
            return AkEventResult::Handled;
        }
        if state.staging.pending_fragments() == 0 {
            /* 没有暂存记录要写回：不创建提交线程。Slot 不在回调里碰介质；
             * Page 在此确认映射刷写与文件同步，失败时把结果状态降为失败。 */
            let page = self.is_page();
            drop(state);
            let effective_status = if page && status == AK_STATUS_SUCCESS {
                match self.callbacks.flush_page() {
                    Ok(()) => status,
                    Err(_) => AK_STATUS_UNSUCCESSFUL,
                }
            } else {
                status
            };
            self.finish_stop_result(attempt, effective_status);
            return AkEventResult::Handled;
        }
        inner.enqueue_commit(state, CommitJob::StopResult { attempt, status });
        AkEventResult::Handled
    }

    pub(crate) fn finish_stop_result(&self, attempt: u32, status: AkStatus) {
        let matched = {
            let mut state = lock_state(self);
            let matched = state.matches_stop(attempt);
            if matched {
                state.stop = StopState::Live;
                self.state_cv.notify_all();
            }
            matched
        };
        if matched && let (Some(disk), Some(session)) = (self.build_disk(), self.session_arc()) {
            session.enqueue_event(Event::StopResult {
                disk,
                attempt,
                status,
            });
        }
    }

    pub(crate) fn notify_data_changed(&self) -> Result<(), NotifyError> {
        let session = self.session_arc().ok_or(NotifyError::SessionClosing)?;
        if !session.is_open() {
            return Err(NotifyError::SessionClosing);
        }
        let handle = match lock_state(self).lifecycle {
            DiskLifecycle::Running(handle) => handle,
            DiskLifecycle::Creating => return Err(NotifyError::NotRunning),
            _ => return Err(NotifyError::DiskGone),
        };
        match session.backend.query_disk_state(handle) {
            Ok(disk_state) => {
                if disk_state.Lifecycle != crate::appkernel::AkLifecycleState::Running as i32 {
                    return Err(NotifyError::NotRunning);
                }
            }
            Err(status) if status == AK_STATUS_NOT_FOUND => return Err(NotifyError::DiskGone),
            Err(status) => return Err(NotifyError::AppKernel(status)),
        }
        match session.backend.notify_disk_data_changed(handle) {
            AK_STATUS_SUCCESS => Ok(()),
            AK_STATUS_NOT_FOUND => Err(NotifyError::DiskGone),
            AK_STATUS_DEVICE_NOT_READY => Err(NotifyError::NotRunning),
            status => Err(NotifyError::AppKernel(status)),
        }
    }
}

impl Disk {
    pub fn device_id(&self) -> u32 {
        self.inner.device_id
    }

    pub fn size_bytes(&self) -> u64 {
        self.inner.size_bytes()
    }

    pub fn snapshot(&self) -> DiskSnapshot {
        self.inner.snapshot()
    }

    pub fn notify_data_changed(&self) -> Result<(), NotifyError> {
        self.inner.notify_data_changed()
    }

    pub fn remove(&self, policy: RemovePolicy) -> Result<bool, RemoveError> {
        self.inner.teardown(policy, false)
    }
}

/// Convert `DiskInner` into the opaque `disk_ctx` given to `AppKernel`.
pub(crate) fn disk_ctx_from_inner(inner: &Arc<DiskInner>) -> *mut c_void {
    Arc::as_ptr(inner).cast_mut().cast::<c_void>()
}
