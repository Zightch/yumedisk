//! Unit tests for BackendRust.

use std::collections::{HashMap, HashSet, VecDeque};
use std::ffi::{CString, c_char, c_void};
use std::sync::atomic::{AtomicBool, AtomicU8, AtomicU32, AtomicUsize, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::thread;
use std::time::{Duration, Instant};

use crate::appkernel::{
    AK_STATUS_SUCCESS, AkComponentVersions, AkDiskEvent, AkDiskEventType, AkDiskOps, AkDiskParams,
    AkDiskState, AkDiskWaitState, AkEventResult, AkLifecycleState::Running, AkOpenParams, AkReadOp,
    AkResponse, AkSessionNotice, AkSessionState, AkSessionStats, AkStatus, AkWriteOp,
    AppKernelBackend,
};
use crate::device::{DiskAccess, DiskCallbacks as HostCallbacks, Section};
use crate::error::{BackendError, CreateDiskError};
use crate::types::{Disk, DiskParams, Event, SessionConfig};
use crate::Session;
use byteio::{ByteIo, Status as ByteIoStatus};

// ---------------------------------------------------------------------------
// Test synchronization and doubles
// ---------------------------------------------------------------------------

pub(super) struct BlockGate {
    pub(super) state: Mutex<(bool, bool)>,
    pub(super) cv: Condvar,
}

impl BlockGate {
    pub(super) fn new() -> Arc<Self> {
        Arc::new(Self {
            state: Mutex::new((false, false)),
            cv: Condvar::new(),
        })
    }

    pub(super) fn enter(&self) {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        state.0 = true;
        self.cv.notify_all();
        while !state.1 {
            state = self.cv.wait(state).unwrap_or_else(|e| e.into_inner());
        }
    }

    pub(super) fn wait_entered(&self) {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        while !state.0 {
            state = self.cv.wait(state).unwrap_or_else(|e| e.into_inner());
        }
    }

    pub(super) fn release(&self) {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        state.1 = true;
        self.cv.notify_all();
    }

    pub(super) fn is_entered(&self) -> bool {
        self.state.lock().unwrap_or_else(|e| e.into_inner()).0
    }
}

pub(super) struct FakeMedia {
    pub(super) data: Box<[AtomicU8]>,
    pub(super) source_enabled: bool,
    pub(super) target_enabled: bool,
    pub(super) section_handle: Option<u64>,
    pub(super) cache_busy: AtomicBool,
    pub(super) discard_calls: AtomicUsize,
    pub(super) adopt_calls: AtomicUsize,
    pub(super) adopt_fail_next: AtomicBool,
    pub(super) adopted: Mutex<Vec<(u64, Vec<u8>)>>,
    pub(super) write_fail_offsets: Mutex<HashSet<u64>>,
    pub(super) write_calls: Mutex<Vec<(u64, Vec<u8>)>>,
    pub(super) read_calls: AtomicUsize,
    pub(super) read_bytes_total: AtomicUsize,
    pub(super) write_bytes_total: AtomicUsize,
    pub(super) read_gate: Mutex<Option<Arc<BlockGate>>>,
    pub(super) write_gate: Mutex<Option<Arc<BlockGate>>>,
    pub(super) adopt_gate: Mutex<Option<Arc<BlockGate>>>,
    pub(super) flush_page_fail: AtomicBool,
    pub(super) flush_page_calls: AtomicUsize,
    pub(super) adopted_pending: AtomicUsize,
    pub(super) drop_counter: Arc<AtomicUsize>,
}

impl FakeMedia {
    pub(super) fn new(size: usize) -> Arc<Self> {
        Self::with_caps(size, false, false, None)
    }

    pub(super) fn with_caps(
        size: usize,
        source_enabled: bool,
        target_enabled: bool,
        section_handle: Option<u64>,
    ) -> Arc<Self> {
        let data: Vec<AtomicU8> = (0..size).map(|_| AtomicU8::new(0)).collect();
        Arc::new(Self {
            data: data.into_boxed_slice(),
            source_enabled,
            target_enabled,
            section_handle,
            cache_busy: AtomicBool::new(false),
            discard_calls: AtomicUsize::new(0),
            adopt_calls: AtomicUsize::new(0),
            adopt_fail_next: AtomicBool::new(false),
            adopted: Mutex::new(Vec::new()),
            write_fail_offsets: Mutex::new(HashSet::new()),
            write_calls: Mutex::new(Vec::new()),
            read_calls: AtomicUsize::new(0),
            read_bytes_total: AtomicUsize::new(0),
            write_bytes_total: AtomicUsize::new(0),
            read_gate: Mutex::new(None),
            write_gate: Mutex::new(None),
            adopt_gate: Mutex::new(None),
            flush_page_fail: AtomicBool::new(false),
            flush_page_calls: AtomicUsize::new(0),
            adopted_pending: AtomicUsize::new(0),
            drop_counter: Arc::new(AtomicUsize::new(0)),
        })
    }

    pub(super) fn drop_counter(&self) -> Arc<AtomicUsize> {
        Arc::clone(&self.drop_counter)
    }

    pub(super) fn set_adopt_gate(&self, gate: Arc<BlockGate>) {
        *self.adopt_gate.lock().unwrap_or_else(|e| e.into_inner()) = Some(gate);
    }

    pub(super) fn set_data(&self, offset: usize, bytes: &[u8]) {
        for (index, byte) in bytes.iter().enumerate() {
            self.data[offset + index].store(*byte, Ordering::SeqCst);
        }
    }

    pub(super) fn data_snapshot(&self, offset: usize, length: usize) -> Vec<u8> {
        self.data[offset..offset + length]
            .iter()
            .map(|cell| cell.load(Ordering::SeqCst))
            .collect()
    }

    pub(super) fn set_write_read_fail(&self, offset: u64) {
        self.write_fail_offsets
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .insert(offset);
    }

    pub(super) fn clear_write_fail(&self, offset: u64) {
        self.write_fail_offsets
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .remove(&offset);
    }

    pub(super) fn write_calls(&self) -> Vec<(u64, Vec<u8>)> {
        self.write_calls
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
    }

    pub(super) fn reset_io_counters(&self) {
        self.read_calls.store(0, Ordering::SeqCst);
        self.read_bytes_total.store(0, Ordering::SeqCst);
        self.write_bytes_total.store(0, Ordering::SeqCst);
        self.write_calls
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clear();
    }

    pub(super) fn read_calls(&self) -> usize {
        self.read_calls.load(Ordering::SeqCst)
    }

    pub(super) fn read_bytes_total(&self) -> usize {
        self.read_bytes_total.load(Ordering::SeqCst)
    }

    pub(super) fn write_bytes_total(&self) -> usize {
        self.write_bytes_total.load(Ordering::SeqCst)
    }

    pub(super) fn adopted_writes(&self) -> Vec<(u64, Vec<u8>)> {
        self.adopted
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
    }

    pub(super) fn adopt_calls(&self) -> usize {
        self.adopt_calls.load(Ordering::SeqCst)
    }

    pub(super) fn discard_calls(&self) -> usize {
        self.discard_calls.load(Ordering::SeqCst)
    }

    pub(super) fn fail_next_adopt(&self) {
        self.adopt_fail_next.store(true, Ordering::SeqCst);
    }

    pub(super) fn set_read_gate(&self, gate: Arc<BlockGate>) {
        *self.read_gate.lock().unwrap_or_else(|e| e.into_inner()) = Some(gate);
    }

    pub(super) fn set_write_gate(&self, gate: Arc<BlockGate>) {
        *self.write_gate.lock().unwrap_or_else(|e| e.into_inner()) = Some(gate);
    }
    pub(super) fn fail_flush_page(&self, fail: bool) {
        self.flush_page_fail.store(fail, Ordering::SeqCst);
    }

    pub(super) fn flush_page_calls(&self) -> usize {
        self.flush_page_calls.load(Ordering::SeqCst)
    }

    pub(super) fn set_adopted_count(&self, count: usize) {
        self.adopted_pending.store(count, Ordering::SeqCst);
    }
}

impl Drop for FakeMedia {
    fn drop(&mut self) {
        self.drop_counter.fetch_add(1, Ordering::SeqCst);
    }
}

impl ByteIo for FakeMedia {
    fn size_bytes(&self) -> u64 {
        self.data.len() as u64
    }

    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), ByteIoStatus> {
        let gate = self.read_gate.lock().unwrap_or_else(|e| e.into_inner()).clone();
        if let Some(gate) = gate {
            gate.enter();
        }
        let offset = offset as usize;
        if offset > self.data.len() || buffer.len() > self.data.len() - offset {
            return Err(ByteIoStatus::OutOfRange);
        }
        self.read_calls.fetch_add(1, Ordering::SeqCst);
        self.read_bytes_total.fetch_add(buffer.len(), Ordering::SeqCst);
        for (index, target) in buffer.iter_mut().enumerate() {
            *target = self.data[offset + index].load(Ordering::SeqCst);
        }
        Ok(())
    }

    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), ByteIoStatus> {
        let gate = self.write_gate.lock().unwrap_or_else(|e| e.into_inner()).clone();
        if let Some(gate) = gate {
            gate.enter();
        }
        if self
            .write_fail_offsets
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .contains(&offset)
        {
            return Err(ByteIoStatus::IoError);
        }
        let offset = offset as usize;
        if offset > self.data.len() || data.len() > self.data.len() - offset {
            return Err(ByteIoStatus::OutOfRange);
        }
        for (index, byte) in data.iter().enumerate() {
            self.data[offset + index].store(*byte, Ordering::SeqCst);
        }
        self.write_bytes_total.fetch_add(data.len(), Ordering::SeqCst);
        self.write_calls
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .push((offset as u64, data.to_vec()));
        Ok(())
    }

    fn fill_range(&self, offset: u64, length: u64, value: u8) -> Result<(), ByteIoStatus> {
        let size = self.data.len() as u64;
        if offset > size || length > size - offset {
            return Err(ByteIoStatus::OutOfRange);
        }
        for index in offset as usize..(offset + length) as usize {
            self.data[index].store(value, Ordering::SeqCst);
        }
        Ok(())
    }

    fn flush(&self) -> Result<(), ByteIoStatus> {
        Ok(())
    }
}

impl HostCallbacks for FakeMedia {
    fn source_ptr(&self, offset: u64, length: usize) -> Option<*const u8> {
        if !self.source_enabled || offset as usize + length > self.data.len() {
            return None;
        }
        Some(self.data[offset as usize..].as_ptr().cast::<u8>())
    }

    fn target_ptr(&self, offset: u64, length: usize) -> Option<*mut u8> {
        if !self.target_enabled || offset as usize + length > self.data.len() {
            return None;
        }
        Some(
            self.data[offset as usize..]
                .as_ptr()
                .cast_mut()
                .cast::<u8>(),
        )
    }

    fn cache_busy(&self) -> bool {
        self.cache_busy.load(Ordering::SeqCst)
    }

    fn discard_pending(&self) {
        self.discard_calls.fetch_add(1, Ordering::SeqCst);
    }

    fn adopt_pending(&self, writes: Vec<(u64, Vec<u8>)>) -> Result<usize, BackendError> {
        self.adopt_calls.fetch_add(1, Ordering::SeqCst);
        let gate = self.adopt_gate.lock().unwrap_or_else(|e| e.into_inner()).clone();
        if let Some(gate) = gate {
            gate.enter();
        }
        if self.adopt_fail_next.swap(false, Ordering::SeqCst) {
            return Err(BackendError::InvalidParameter);
        }
        self.adopted
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .extend(writes.iter().cloned());
        for (offset, bytes) in &writes {
            let offset = *offset as usize;
            if offset + bytes.len() > self.data.len() {
                return Err(BackendError::InvalidParameter);
            }
            for (index, byte) in bytes.iter().enumerate() {
                self.data[offset + index].store(*byte, Ordering::SeqCst);
            }
        }
        Ok(writes.len())
    }

    fn adopted_count(&self) -> usize {
        self.adopted_pending.load(Ordering::SeqCst)
    }

    fn flush_page(&self) -> Result<(), BackendError> {
        self.flush_page_calls.fetch_add(1, Ordering::SeqCst);
        if self.flush_page_fail.load(Ordering::SeqCst) {
            Err(BackendError::InvalidParameter)
        } else {
            Ok(())
        }
    }
}

pub(super) struct FakeDiskRecord {
    pub(super) params: AkDiskParams,
    pub(super) ops: AkDiskOps,
    pub(super) ctx: usize,
}

pub(super) struct FakeBackend {
    pub(super) open_status: Mutex<Option<AkStatus>>,
    pub(super) open_calls: AtomicUsize,
    pub(super) open_capacities: Mutex<(u32, u32)>,
    pub(super) log_fn: Mutex<Option<unsafe extern "C" fn(*mut c_void, i32, *const c_char)>>,
    pub(super) log_ctx: Mutex<usize>,
    pub(super) next_disk: AtomicU32,
    pub(super) create_status: Mutex<Option<AkStatus>>,
    pub(super) create_hook: Mutex<Option<Arc<dyn Fn() + Send + Sync>>>,
    pub(super) during_create: Mutex<VecDeque<(AkDiskEventType, u32, AkStatus)>>,
    pub(super) disks: Mutex<HashMap<u32, FakeDiskRecord>>,
    pub(super) responses: Mutex<VecDeque<AkResponse>>,
    pub(super) notices: Mutex<VecDeque<AkSessionNotice>>,
    pub(super) remove_results: Mutex<VecDeque<AkStatus>>,
    pub(super) remove_calls: Mutex<Vec<u32>>,
    pub(super) remove_hook: Mutex<Option<Arc<dyn Fn() + Send + Sync>>>,
    pub(super) notify_result: Mutex<AkStatus>,
    pub(super) notify_calls: Mutex<Vec<u32>>,
    pub(super) close_calls: AtomicUsize,
    pub(super) close_hook: Mutex<Option<Arc<dyn Fn() + Send + Sync>>>,
    pub(super) response_poll_error: Mutex<Option<AkStatus>>,
    pub(super) session_state: Mutex<AkSessionState>,
    pub(super) session_state_error: Mutex<Option<AkStatus>>,
    pub(super) session_stats: Mutex<AkSessionStats>,
    pub(super) session_stats_error: Mutex<Option<AkStatus>>,
    pub(super) component_versions: Mutex<AkComponentVersions>,
    pub(super) disk_query_errors: Mutex<HashMap<u32, AkStatus>>,
    pub(super) disk_states: Mutex<HashMap<u32, AkDiskState>>,
    pub(super) disk_wait_states: Mutex<HashMap<u32, AkDiskWaitState>>,
}

impl FakeBackend {
    pub(super) fn new() -> Arc<Self> {
        Arc::new(Self {
            open_status: Mutex::new(None),
            open_calls: AtomicUsize::new(0),
            open_capacities: Mutex::new((0, 0)),
            log_fn: Mutex::new(None),
            log_ctx: Mutex::new(0),
            next_disk: AtomicU32::new(0x100),
            create_status: Mutex::new(None),
            create_hook: Mutex::new(None),
            during_create: Mutex::new(VecDeque::new()),
            disks: Mutex::new(HashMap::new()),
            responses: Mutex::new(VecDeque::new()),
            notices: Mutex::new(VecDeque::new()),
            remove_results: Mutex::new(VecDeque::new()),
            remove_calls: Mutex::new(Vec::new()),
            remove_hook: Mutex::new(None),
            notify_result: Mutex::new(AK_STATUS_SUCCESS),
            notify_calls: Mutex::new(Vec::new()),
            close_calls: AtomicUsize::new(0),
            close_hook: Mutex::new(None),
            response_poll_error: Mutex::new(None),
            session_state: Mutex::new(AkSessionState {
                Lifecycle: Running as i32,
                SessionId: 0x1234,
                HeartbeatRunning: 1,
                TransportReady: 1,
                DiskCount: 0,
                AppKernelVersionBe: 0x0001_0203,
                KmdfVersionBe: 0x0001_0203,
                KmdfMaxDisks: 16,
                LastError: 0,
            }),
            session_state_error: Mutex::new(None),
            session_stats: Mutex::new(AkSessionStats {
                HeartbeatSent: 11,
                CommandFailures: 2,
                ProtocolFailures: 3,
                ResponsesQueued: 4,
                ResponsesDropped: 0,
                SessionNoticesQueued: 5,
                SessionNoticesDropped: 1,
            }),
            session_stats_error: Mutex::new(None),
            component_versions: Mutex::new(AkComponentVersions {
                AppKernelVersionBe: 0x0102_0304,
                KmdfVersionBe: 0x0506_0708,
                KmdfMaxDisks: 8,
            }),
            disk_query_errors: Mutex::new(HashMap::new()),
            disk_states: Mutex::new(HashMap::new()),
            disk_wait_states: Mutex::new(HashMap::new()),
        })
    }

    pub(super) fn set_create_failure(&self, status: AkStatus) {
        *self.create_status.lock().unwrap_or_else(|e| e.into_inner()) = Some(status);
    }

    pub(super) fn push_during_create_event(
        &self,
        event_type: AkDiskEventType,
        flags: u32,
        status: AkStatus,
    ) {
        self.during_create
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .push_back((event_type, flags, status));
    }

    pub(super) fn set_create_hook(&self, hook: Arc<dyn Fn() + Send + Sync>) {
        *self.create_hook.lock().unwrap_or_else(|e| e.into_inner()) = Some(hook);
    }

    pub(super) fn set_remove_hook(&self, hook: Arc<dyn Fn() + Send + Sync>) {
        *self.remove_hook.lock().unwrap_or_else(|e| e.into_inner()) = Some(hook);
    }

    pub(super) fn set_close_hook(&self, hook: Arc<dyn Fn() + Send + Sync>) {
        *self.close_hook.lock().unwrap_or_else(|e| e.into_inner()) = Some(hook);
    }

    pub(super) fn set_response_poll_error(&self, status: Option<AkStatus>) {
        *self
            .response_poll_error
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = status;
    }

    pub(super) fn push_remove_result(&self, status: AkStatus) {
        self.remove_results
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .push_back(status);
    }

    pub(super) fn push_response(&self, response: AkResponse) {
        self.responses
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .push_back(response);
    }

    pub(super) fn push_notice(&self, notice: AkSessionNotice) {
        self.notices
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .push_back(notice);
    }

    pub(super) fn remove_calls(&self) -> Vec<u32> {
        self.remove_calls
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
    }

    pub(super) fn notify_calls(&self) -> Vec<u32> {
        self.notify_calls
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
    }

    pub(super) fn close_calls(&self) -> usize {
        self.close_calls.load(Ordering::SeqCst)
    }

    pub(super) fn open_calls(&self) -> usize {
        self.open_calls.load(Ordering::SeqCst)
    }

    pub(super) fn record_for_handle(&self, handle: u32) -> DiskCallbacks {
        let disks = self.disks.lock().unwrap_or_else(|e| e.into_inner());
        let record = disks.get(&handle).expect("disk record");
        DiskCallbacks {
            ops: record.ops,
            ctx: record.ctx,
        }
    }

    pub(super) fn params_for_handle(&self, handle: u32) -> AkDiskParams {
        let disks = self.disks.lock().unwrap_or_else(|e| e.into_inner());
        disks.get(&handle).expect("disk record").params
    }

    pub(super) fn emit_log(&self, line: &str) {
        let log_fn = *self.log_fn.lock().unwrap_or_else(|e| e.into_inner());
        let log_ctx = *self.log_ctx.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(log_fn) = log_fn {
            let text = CString::new(line).expect("cstring");
            // SAFETY: LogFn and LogCtx came from AkOpen; tests emit while the session lives.
            unsafe {
                log_fn(log_ctx as *mut c_void, 1, text.as_ptr());
            }
        }
    }

    pub(super) fn set_disk_state(&self, handle: u32, state: AkDiskState) {
        self.disk_states
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .insert(handle, state);
    }

    pub(super) fn set_disk_query_error(&self, handle: u32, status: AkStatus) {
        self.disk_query_errors
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .insert(handle, status);
    }

    pub(super) fn clear_disk_query_error(&self, handle: u32) {
        self.disk_query_errors
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .remove(&handle);
    }

    pub(super) fn set_wait_state(&self, handle: u32, state: AkDiskWaitState) {
        self.disk_wait_states
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .insert(handle, state);
    }

    pub(super) fn set_session_state_error(&self, status: Option<AkStatus>) {
        *self
            .session_state_error
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = status;
    }

    pub(super) fn set_notify_result(&self, status: AkStatus) {
        *self.notify_result.lock().unwrap_or_else(|e| e.into_inner()) = status;
    }
}

impl AppKernelBackend for FakeBackend {
    fn open(&self, params: &AkOpenParams) -> Result<u32, AkStatus> {
        self.open_calls.fetch_add(1, Ordering::SeqCst);
        if let Some(status) = *self.open_status.lock().unwrap_or_else(|e| e.into_inner()) {
            return Err(status);
        }
        *self
            .open_capacities
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = (
            params.InitialResponseQueueCapacity,
            params.InitialSessionNoticeQueueCapacity,
        );
        *self.log_fn.lock().unwrap_or_else(|e| e.into_inner()) = params.LogFn;
        *self.log_ctx.lock().unwrap_or_else(|e| e.into_inner()) = params.LogCtx as usize;
        Ok(42)
    }

    fn close(&self, _session: u32) {
        self.close_calls.fetch_add(1, Ordering::SeqCst);
        if let Some(hook) = self
            .close_hook
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
        {
            hook();
        }
    }

    fn create_disk(
        &self,
        _session: u32,
        params: &AkDiskParams,
        ops: &AkDiskOps,
        disk_ctx: *mut c_void,
    ) -> Result<u32, AkStatus> {
        if let Some(status) = *self.create_status.lock().unwrap_or_else(|e| e.into_inner()) {
            return Err(status);
        }
        if let Some(hook) = self
            .create_hook
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
        {
            hook();
        }
        let handle = self.next_disk.fetch_add(1, Ordering::SeqCst);
        self.disks.lock().unwrap_or_else(|e| e.into_inner()).insert(
            handle,
            FakeDiskRecord {
                params: *params,
                ops: *ops,
                ctx: disk_ctx as usize,
            },
        );
        let events: Vec<(AkDiskEventType, u32, AkStatus)> = {
            let mut queue = self.during_create.lock().unwrap_or_else(|e| e.into_inner());
            queue.drain(..).collect()
        };
        if let Some(on_event) = ops.on_event {
            for (event_type, flags, status) in events {
                let event = AkDiskEvent {
                    Type: event_type,
                    DiskRuntimeId: u64::from(handle),
                    Flags: flags,
                    Status: status,
                };
                // SAFETY: disk_ctx is the registered context and event lives for the call.
                unsafe {
                    let _ = on_event(disk_ctx, &event);
                }
            }
        }
        Ok(handle)
    }

    fn remove_disk(&self, disk: u32) -> AkStatus {
        self.remove_calls
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .push(disk);
        if let Some(hook) = self
            .remove_hook
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
        {
            hook();
        }
        self.remove_results
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .pop_front()
            .unwrap_or(AK_STATUS_SUCCESS)
    }

    fn notify_disk_data_changed(&self, disk: u32) -> AkStatus {
        self.notify_calls
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .push(disk);
        *self.notify_result.lock().unwrap_or_else(|e| e.into_inner())
    }

    fn poll_response(&self, _session: u32) -> Result<Option<AkResponse>, AkStatus> {
        if let Some(status) = *self
            .response_poll_error
            .lock()
            .unwrap_or_else(|e| e.into_inner())
        {
            return Err(status);
        }
        Ok(self
            .responses
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .pop_front())
    }

    fn poll_session_notice(&self, _session: u32) -> Result<Option<AkSessionNotice>, AkStatus> {
        Ok(self
            .notices
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .pop_front())
    }

    fn query_session_state(&self, _session: u32) -> Result<AkSessionState, AkStatus> {
        if let Some(status) = *self
            .session_state_error
            .lock()
            .unwrap_or_else(|e| e.into_inner())
        {
            return Err(status);
        }
        Ok(*self.session_state.lock().unwrap_or_else(|e| e.into_inner()))
    }

    fn query_session_stats(&self, _session: u32) -> Result<AkSessionStats, AkStatus> {
        if let Some(status) = *self
            .session_stats_error
            .lock()
            .unwrap_or_else(|e| e.into_inner())
        {
            return Err(status);
        }
        Ok(*self.session_stats.lock().unwrap_or_else(|e| e.into_inner()))
    }

    fn query_component_versions(&self) -> Result<AkComponentVersions, AkStatus> {
        Ok(*self
            .component_versions
            .lock()
            .unwrap_or_else(|e| e.into_inner()))
    }

    fn query_disk_state(&self, disk: u32) -> Result<AkDiskState, AkStatus> {
        if let Some(status) = self
            .disk_query_errors
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .get(&disk)
            .copied()
        {
            return Err(status);
        }
        let states = self.disk_states.lock().unwrap_or_else(|e| e.into_inner());
        Ok(states.get(&disk).copied().unwrap_or(AkDiskState {
            Lifecycle: Running as i32,
            DiskRuntimeId: u64::from(disk),
            LastError: 0,
        }))
    }

    fn query_disk_wait_state(&self, disk: u32) -> Result<AkDiskWaitState, AkStatus> {
        let states = self
            .disk_wait_states
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        Ok(states.get(&disk).copied().unwrap_or(AkDiskWaitState {
            Stage: 0,
            DiskHandle: disk,
            ..AkDiskWaitState::default()
        }))
    }
}

#[derive(Clone, Copy)]
pub(super) struct DiskCallbacks {
    pub(super) ops: AkDiskOps,
    pub(super) ctx: usize,
}

impl DiskCallbacks {
    pub(super) fn ctx(&self) -> *mut c_void {
        self.ctx as *mut c_void
    }

    pub(super) fn read_bytes(&self, offset: u64, length: usize) -> (AkStatus, Vec<u8>) {
        let op = AkReadOp {
            DiskRuntimeId: 0,
            EventId: 0,
            Lba: offset / 512,
            OffsetBytes: offset,
            BlockCount: 0,
            DataLength: length as u32,
            Flags: 0,
        };
        let mut out = vec![0u8; length];
        let mut out_length = 0u32;
        let read_bytes = self.ops.read_bytes.expect("read_bytes");
        // SAFETY: pointers are valid for the call and out has DataLength bytes.
        let status = unsafe {
            read_bytes(
                self.ctx(),
                &op,
                out.as_mut_ptr().cast::<c_void>(),
                &mut out_length,
            )
        };
        out.truncate(out_length as usize);
        (status, out)
    }

    pub(super) fn acquire_slot(&self, capacity: u32) -> *mut c_void {
        let acquire = self.ops.acquire_write_slot_buffer.expect("acquire slot");
        // SAFETY: ctx is the live disk context.
        unsafe { acquire(self.ctx(), capacity) }
    }

    pub(super) fn release_slot(&self, pointer: *mut c_void, capacity: u32) {
        let release = self.ops.release_write_slot_buffer.expect("release slot");
        // SAFETY: pointer was acquired from the same disk callbacks.
        unsafe {
            release(self.ctx(), pointer, capacity);
        }
    }

    pub(super) fn stage_write(
        &self,
        event_id: u64,
        seq: u32,
        total_seq: u32,
        offset: u64,
        payload: &[u8],
    ) -> AkStatus {
        let payload_offset = 8usize;
        let capacity = (payload_offset + payload.len().max(1)) as u32;
        let slot = self.acquire_slot(capacity);
        assert!(!slot.is_null());
        if !payload.is_empty() {
            // SAFETY: acquire returned a writable buffer of `capacity` bytes.
            unsafe {
                let buffer = std::slice::from_raw_parts_mut(slot.cast::<u8>(), capacity as usize);
                buffer[payload_offset..payload_offset + payload.len()].copy_from_slice(payload);
            }
        }
        let data_pointer = slot
            .cast::<u8>()
            .wrapping_add(payload_offset)
            .cast::<c_void>();
        let op = AkWriteOp {
            DiskRuntimeId: 0,
            EventId: event_id,
            Seq: seq,
            TotalSeq: total_seq,
            Lba: offset / 512,
            OffsetBytes: offset,
            ByteOffsetInWrite: 0,
            DataLength: payload.len() as u32,
            Flags: 0,
        };
        let mut replacement = std::ptr::null_mut();
        let stage = self.ops.stage_write.expect("stage_write");
        // SAFETY: all pointers reference valid memory according to the callback contract.
        let status = unsafe {
            stage(
                self.ctx(),
                &op,
                slot,
                capacity,
                data_pointer.cast_const(),
                payload.len() as u32,
                &mut replacement,
            )
        };
        if status == AK_STATUS_SUCCESS {
            assert!(replacement.is_null());
        } else {
            self.release_slot(slot, capacity);
        }
        status
    }

    pub(super) fn stage_write_raw(
        &self,
        op: AkWriteOp,
        slot: *mut c_void,
        capacity: u32,
        data_pointer: *const c_void,
        data_length: u32,
    ) -> (AkStatus, *mut c_void) {
        let mut replacement = std::ptr::null_mut();
        let stage = self.ops.stage_write.expect("stage_write");
        // SAFETY: the caller supplies callback-contract pointers for this raw test.
        let status = unsafe {
            stage(
                self.ctx(),
                &op,
                slot,
                capacity,
                data_pointer,
                data_length,
                &mut replacement,
            )
        };
        (status, replacement)
    }

    pub(super) fn write_event_finished(&self, event_id: u64, status: AkStatus) {
        let finished = self.ops.write_event_finished.expect("write_event_finished");
        // SAFETY: ctx is the live disk context.
        unsafe {
            finished(self.ctx(), event_id, status);
        }
    }

    pub(super) fn on_event(
        &self,
        event_type: AkDiskEventType,
        flags: u32,
        status: AkStatus,
    ) -> AkEventResult {
        let event = AkDiskEvent {
            Type: event_type,
            DiskRuntimeId: 0,
            Flags: flags,
            Status: status,
        };
        let on_event = self.ops.on_event.expect("on_event");
        // SAFETY: ctx is live and event is valid for the call.
        unsafe { on_event(self.ctx(), &event) }
    }

    pub(super) fn read_source(&self, offset: u64, length: usize) -> (AkStatus, *const c_void, u32) {
        let op = AkReadOp {
            DiskRuntimeId: 0,
            EventId: 0,
            Lba: offset / 512,
            OffsetBytes: offset,
            BlockCount: 0,
            DataLength: length as u32,
            Flags: 0,
        };
        let mut source: *const c_void = std::ptr::null();
        let mut out_length = 0u32;
        let read_source = self.ops.read_source.expect("read_source");
        // SAFETY: output pointers are valid and ctx is live.
        let status = unsafe { read_source(self.ctx(), &op, &mut source, &mut out_length) };
        (status, source, out_length)
    }

    pub(super) fn release_read_sources(&self, count: u32) {
        let release = self.ops.release_read_sources.expect("release_read_sources");
        // SAFETY: ctx is live.
        unsafe {
            release(self.ctx(), count);
        }
    }

    pub(super) fn write_target(&self, offset: u64, length: usize) -> (AkStatus, *mut c_void) {
        let op = AkWriteOp {
            DiskRuntimeId: 0,
            EventId: 0,
            Seq: 0,
            TotalSeq: 1,
            Lba: offset / 512,
            OffsetBytes: offset,
            ByteOffsetInWrite: 0,
            DataLength: length as u32,
            Flags: 0,
        };
        let mut target = std::ptr::null_mut();
        let write_target = self.ops.write_target.expect("write_target");
        // SAFETY: output pointer is valid and ctx is live.
        let status = unsafe { write_target(self.ctx(), &op, &mut target) };
        (status, target)
    }

    pub(super) fn release_write_targets(&self, count: u32) {
        let release = self
            .ops
            .release_write_targets
            .expect("release_write_targets");
        // SAFETY: ctx is live.
        unsafe {
            release(self.ctx(), count);
        }
    }
}

// ---------------------------------------------------------------------------
// Shared test helpers
// ---------------------------------------------------------------------------

pub(super) const MEDIA_SIZE: usize = 64 * 1024;

pub(super) fn small_params() -> DiskParams {
    DiskParams {
        queue_depth: 16,
        write_slot_bytes: 4096,
        ..DiskParams::default()
    }
}

pub(super) fn open_fake(config: SessionConfig) -> (Arc<FakeBackend>, Session) {
    let fake = FakeBackend::new();
    let backend: Arc<dyn AppKernelBackend> = fake.clone();
    let session = crate::session::open_with_backend(config, backend).expect("open");
    (fake, session)
}

pub(super) fn open_default() -> (Arc<FakeBackend>, Session) {
    open_fake(SessionConfig::default())
}

pub(super) fn fake_callbacks(media: &Arc<FakeMedia>) -> Arc<dyn HostCallbacks> {
    Arc::clone(media) as Arc<dyn HostCallbacks>
}

pub(super) fn fake_access(media: &Arc<FakeMedia>) -> DiskAccess {
    match media.section_handle.filter(|handle| *handle != 0) {
        Some(handle) => DiskAccess::Page(Section {
            handle,
            size_bytes: media.size_bytes(),
        }),
        None => DiskAccess::Slot(Arc::clone(media) as Arc<dyn ByteIo>),
    }
}

pub(super) fn create_fake_disk(
    session: &Session,
    params: DiskParams,
    media: &Arc<FakeMedia>,
) -> Result<Disk, CreateDiskError> {
    session.create_disk(params, fake_access(media), fake_callbacks(media))
}

pub(super) fn create_disk(
    session: &Session,
    fake: &FakeBackend,
    media: &Arc<FakeMedia>,
) -> (Disk, DiskCallbacks) {
    let disk = create_fake_disk(session, small_params(), media).expect("create disk");
    let callbacks = fake.record_for_handle(disk.snapshot().disk_handle);
    (disk, callbacks)
}

pub(super) fn wait_until(mut predicate: impl FnMut() -> bool, timeout: Duration) -> bool {
    let start = Instant::now();
    while start.elapsed() < timeout {
        if predicate() {
            return true;
        }
        thread::sleep(Duration::from_millis(1));
    }
    predicate()
}

pub(super) fn expect_event(session: &Session) -> Event {
    session
        .next_event(Some(Duration::from_secs(2)))
        .expect("expected event")
}

pub(super) fn expect_err<T, E>(result: Result<T, E>, message: &str) -> E {
    match result {
        Ok(_) => panic!("{message}"),
        Err(error) => error,
    }
}
