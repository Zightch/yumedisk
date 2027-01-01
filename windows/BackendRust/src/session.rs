//! Session object, event stream, notification thread and close coordination.

use std::collections::{BTreeMap, VecDeque};
use std::ffi::c_void;
use std::sync::atomic::{AtomicBool, AtomicU8, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::thread::JoinHandle;
use std::time::Duration;

use crate::appkernel::{AkDiskOps, AkDiskParams, AkOpenParams, AppKernelBackend, RealBackend};
use crate::callbacks;
use crate::config;
use crate::diagnostics::{BackendDiagnosticHandle, DiagCache, LogBuffer, ak_log_callback};
use crate::disk::{DiskInner, disk_ctx_from_inner, new_disk};
use crate::error::{CreateDiskError, CreateDiskErrorKind, SessionError};
use crate::events::run_notification_thread;
use crate::device::{DiskAccess, DiskCallbacks};
use crate::types::{
    CloseReport, ComponentVersionSnapshot, Disk, DiskParams, Event, RemovePolicy, SessionConfig,
    SessionSnapshot, SessionStats,
};

const PHASE_OPEN: u8 = 0;
const PHASE_CLOSING: u8 = 1;
const PHASE_CLOSED: u8 = 2;

pub(crate) struct EventQueueState {
    pub(crate) events: VecDeque<Event>,
    pub(crate) capacity: usize,
}

pub(crate) struct SessionInner {
    pub(crate) backend: Arc<dyn AppKernelBackend>,
    pub(crate) session_handle: u32,
    phase: AtomicU8,
    pub(crate) broken: AtomicBool,
    pub(crate) events: Mutex<EventQueueState>,
    pub(crate) events_cv: Condvar,
    pub(crate) disks: Mutex<BTreeMap<u32, Arc<DiskInner>>>,
    pub(crate) logs: Arc<LogBuffer>,
    // Serializes create/close. A completed close stores its report for every later caller.
    gate: Mutex<Option<CloseReport>>,
    pub(crate) diagnostics: Mutex<DiagCache>,
    notify_thread: Mutex<Option<JoinHandle<()>>>,
}

impl SessionInner {
    pub(crate) fn is_open(&self) -> bool {
        self.phase.load(Ordering::SeqCst) == PHASE_OPEN
    }

    pub(crate) fn closed(&self) -> bool {
        self.phase.load(Ordering::SeqCst) == PHASE_CLOSED
    }

    pub(crate) fn local_state_text(&self) -> &'static str {
        match self.phase.load(Ordering::SeqCst) {
            PHASE_CLOSED => "lifecycle=closed",
            PHASE_CLOSING => "lifecycle=closing",
            _ if self.is_broken() => "lifecycle=broken",
            _ => "lifecycle=unknown",
        }
    }

    pub(crate) fn is_broken(&self) -> bool {
        self.broken.load(Ordering::SeqCst)
    }

    pub(crate) fn accepts_new_io(&self) -> bool {
        self.is_open() && !self.is_broken()
    }

    pub(crate) fn wake_all_disks(&self) {
        for disk in self.registered_disks() {
            disk.wake_waiters();
        }
    }

    pub(crate) fn log_line(&self, line: String) {
        self.logs.push(line);
    }

    pub(crate) fn remove_disk_entry(&self, disk: &DiskInner) {
        let mut map = self.disks.lock().unwrap_or_else(|e| e.into_inner());
        let id = disk.device_id();
        if map
            .get(&id)
            .is_some_and(|current| std::ptr::eq(Arc::as_ptr(current), disk))
        {
            map.remove(&id);
        }
    }

    fn snapshot_disks(&self) -> Vec<Disk> {
        self.registered_disks()
            .into_iter()
            .filter(|inner| !crate::disk::lock_state(inner).lifecycle.creating())
            .map(|inner| Disk { inner })
            .collect()
    }

    fn begin_closing(&self) {
        // Change the wait predicate under the same mutex used by next_event.
        {
            let _queue = self.events.lock().unwrap_or_else(|e| e.into_inner());
            self.phase.store(PHASE_CLOSING, Ordering::SeqCst);
            self.events_cv.notify_all();
        }
        self.wake_all_disks();
        let handle = self
            .notify_thread
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .take();
        if let Some(handle) = handle {
            handle.thread().unpark();
            let _ = handle.join();
        }
    }

    fn finish_closing(&self) {
        let mut queue = self.events.lock().unwrap_or_else(|e| e.into_inner());
        queue.events.clear();
        self.phase.store(PHASE_CLOSED, Ordering::SeqCst);
        self.events_cv.notify_all();
    }

    fn registered_disks(&self) -> Vec<Arc<DiskInner>> {
        let map = self.disks.lock().unwrap_or_else(|e| e.into_inner());
        map.values().cloned().collect()
    }

    pub(crate) fn close(&self) -> CloseReport {
        let mut completed = self.gate.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(report) = *completed {
            return report;
        }
        // A panic still releases the mutex. Never repeat a partially completed AkClose.
        *completed = Some(CloseReport::default());
        self.begin_closing();
        let mut report = CloseReport::default();
        for disk in self.registered_disks() {
            if let Ok(true) = disk.teardown(RemovePolicy::Discard, true) {
                report.disks_released += 1;
            }
        }
        self.backend.close(self.session_handle);
        let leftover = std::mem::take(&mut *self.disks.lock().unwrap_or_else(|e| e.into_inner()));
        for disk in leftover.into_values() {
            disk.force_discard_local();
        }
        self.finish_closing();
        *completed = Some(report);
        report
    }

    /// Discard-only teardown used by `Drop`.
    ///
    /// `AkClose` is intentionally not called on this path, so `AppKernel` still
    /// holds `session` / `disk_ctx` / `LogCtx` pointers afterwards. Keep the
    /// session object, its disk table (and therefore `DiskInner`, the media and
    /// the log buffer) alive by leaking the `Arc` in `Drop for Session`.
    fn drop_shutdown(&self) -> bool {
        if self.closed() {
            return false;
        }
        if self.is_open() {
            self.begin_closing();
            for disk in self.registered_disks() {
                disk.force_discard_local();
            }
            self.finish_closing();
        }
        true
    }

    fn create_disk(
        self: &Arc<Self>,
        params: DiskParams,
        access: DiskAccess,
        callbacks: Arc<dyn DiskCallbacks>,
    ) -> Result<Disk, CreateDiskError> {
        let _gate = self.gate.lock().unwrap_or_else(|e| e.into_inner());
        if !self.is_open() {
            return Err(CreateDiskError::new(CreateDiskErrorKind::SessionClosing));
        }
        if self.is_broken() {
            return Err(CreateDiskError::new(CreateDiskErrorKind::AppKernel(
                crate::appkernel::AK_STATUS_DEVICE_NOT_READY,
            )));
        }

        let media_size = access.size_bytes();
        let page_section = match access.page_section() {
            Some(section) if section.handle == 0 => {
                return Err(CreateDiskError::new(CreateDiskErrorKind::InvalidConfig));
            }
            Some(section) => Some(section.handle),
            None => None,
        };
        let validated =
            match config::validate_disk_params(&params, media_size, page_section.is_some()) {
                Ok(validated) => validated,
                Err(kind) => return Err(CreateDiskError::new(kind)),
            };

        let device_id = match self.allocate_device_id(params.device_id) {
            Ok(device_id) => device_id,
            Err(kind) => return Err(CreateDiskError::new(kind)),
        };

        let ak_params: AkDiskParams =
            config::build_ak_disk_params(&params, &validated, media_size, device_id, page_section);
        let ops: AkDiskOps = callbacks::disk_ops(page_section.is_some());

        let disk = new_disk(
            Arc::downgrade(self),
            device_id,
            params,
            access,
            callbacks,
        );
        {
            let mut map = self.disks.lock().unwrap_or_else(|e| e.into_inner());
            map.insert(device_id, Arc::clone(&disk));
        }
        let context = disk_ctx_from_inner(&disk);
        match self
            .backend
            .create_disk(self.session_handle, &ak_params, &ops, context)
        {
            Ok(handle) => {
                disk.mark_created(handle);
                Ok(Disk { inner: disk })
            }
            Err(status) => {
                self.remove_disk_entry(&disk);
                disk.mark_create_failed();
                Err(CreateDiskError::new(CreateDiskErrorKind::AppKernel(status)))
            }
        }
    }

    fn allocate_device_id(&self, requested: Option<u32>) -> Result<u32, CreateDiskErrorKind> {
        let map = self.disks.lock().unwrap_or_else(|e| e.into_inner());
        match requested {
            Some(device_id) => {
                if map.contains_key(&device_id) {
                    Err(CreateDiskErrorKind::DeviceIdInUse)
                } else {
                    Ok(device_id)
                }
            }
            None => {
                let mut candidate = 1u32;
                for key in map.keys() {
                    if *key < candidate {
                        continue;
                    }
                    if *key == candidate {
                        match candidate.checked_add(1) {
                            Some(next) => candidate = next,
                            None => return Err(CreateDiskErrorKind::NoFreeDeviceId),
                        }
                    } else {
                        break;
                    }
                }
                if candidate == 0 {
                    Err(CreateDiskErrorKind::NoFreeDeviceId)
                } else {
                    Ok(candidate)
                }
            }
        }
    }
}

fn open_inner(
    config: SessionConfig,
    backend: Arc<dyn AppKernelBackend>,
) -> Result<Session, SessionError> {
    config::validate_session_config(&config)?;
    let logs = Arc::new(LogBuffer::new());
    let open_params = AkOpenParams {
        InitialResponseQueueCapacity: config.initial_response_queue_capacity,
        InitialSessionNoticeQueueCapacity: config.initial_session_notice_queue_capacity,
        LogFn: Some(ak_log_callback),
        LogCtx: Arc::as_ptr(&logs).cast_mut().cast::<c_void>(),
    };
    let session_handle = backend
        .open(&open_params)
        .map_err(SessionError::AppKernel)?;
    let capacity = config.initial_response_queue_capacity as usize;
    let inner = Arc::new(SessionInner {
        backend,
        session_handle,
        phase: AtomicU8::new(PHASE_OPEN),
        broken: AtomicBool::new(false),
        events: Mutex::new(EventQueueState {
            events: VecDeque::new(),
            capacity,
        }),
        events_cv: Condvar::new(),
        disks: Mutex::new(BTreeMap::new()),
        logs,
        gate: Mutex::new(None),
        diagnostics: Mutex::new(DiagCache::default()),
        notify_thread: Mutex::new(None),
    });
    {
        let weak = Arc::downgrade(&inner);
        let handle = match std::thread::Builder::new()
            .name(format!("backend-notify-{}", inner.session_handle))
            .spawn(move || run_notification_thread(weak))
        {
            Ok(handle) => handle,
            Err(err) => {
                let error = err.raw_os_error().unwrap_or_default() as u32;
                inner.backend.close(inner.session_handle);
                return Err(SessionError::Win32(error));
            }
        };
        let mut guard = inner
            .notify_thread
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        *guard = Some(handle);
    }
    inner.refresh_diag();
    Ok(Session { inner })
}

/// Opening a session; the only public constructor.
pub struct Session {
    pub(crate) inner: Arc<SessionInner>,
}

impl Session {
    pub fn open(config: SessionConfig) -> Result<Session, SessionError> {
        open_inner(config, Arc::new(RealBackend))
    }

    pub fn create_disk(
        &self,
        params: DiskParams,
        access: DiskAccess,
        callbacks: Arc<dyn DiskCallbacks>,
    ) -> Result<Disk, CreateDiskError> {
        self.inner.create_disk(params, access, callbacks)
    }

    pub fn disks(&self) -> Vec<Disk> {
        self.inner.snapshot_disks()
    }

    pub fn next_event(&self, timeout: Option<Duration>) -> Option<Event> {
        self.inner.next_event(timeout)
    }

    pub fn close(&self) -> CloseReport {
        self.inner.close()
    }

    pub fn snapshot(&self) -> SessionSnapshot {
        let session_state_text = self.inner.session_state_text();
        let stats = self.inner.stats();
        let disks: Vec<Disk> = self.disks();
        let disks = disks.iter().map(|disk| disk.snapshot()).collect();
        SessionSnapshot {
            session_state_text,
            stats,
            disks,
        }
    }

    pub fn stats(&self) -> SessionStats {
        self.inner.stats()
    }

    pub fn session_state_text(&self) -> String {
        self.inner.session_state_text()
    }

    pub fn component_version_snapshot(&self) -> ComponentVersionSnapshot {
        self.inner.component_version_snapshot()
    }

    pub fn log_lines(&self) -> Vec<String> {
        self.inner.logs.snapshot()
    }

    pub fn diagnostic_handle(&self) -> BackendDiagnosticHandle {
        BackendDiagnosticHandle::new(Arc::downgrade(&self.inner))
    }
}

impl Drop for Session {
    fn drop(&mut self) {
        if self.inner.drop_shutdown() {
            // `Drop` must not call AkClose. AppKernel keeps using LogCtx and
            // disk_ctx until the process exits, so keep the session graph alive.
            std::mem::forget(Arc::clone(&self.inner));
        }
    }
}

#[cfg(test)]
pub(crate) fn open_with_backend(
    config: SessionConfig,
    backend: Arc<dyn AppKernelBackend>,
) -> Result<Session, SessionError> {
    open_inner(config, backend)
}
