//! Diagnostic cache, logs and nonblocking snapshots.
use crate::appkernel::{
    AkComponentVersions, AkDiskWaitStage, AkLifecycleState, AkSessionState, AkSessionStats,
    AkStatus, AppKernelBackend, RealBackend,
};
use crate::session::SessionInner;
use crate::types::{
    BackendDiagnosticSnapshot, ComponentVersionSnapshot, DiskWaitSnapshot, MAX_LOG_LINES,
    SessionStats,
};
use std::collections::VecDeque;
use std::ffi::{CStr, c_char, c_void};
use std::sync::{Mutex, Weak};
use std::time::{SystemTime, UNIX_EPOCH};

pub(crate) struct LogBuffer {
    lines: Mutex<VecDeque<String>>,
}

impl LogBuffer {
    pub(crate) fn new() -> Self {
        Self {
            lines: Mutex::new(VecDeque::new()),
        }
    }

    pub(crate) fn push(&self, line: String) {
        let mut lines = self.lines.lock().unwrap_or_else(|e| e.into_inner());
        if lines.len() >= MAX_LOG_LINES {
            lines.pop_front();
        }
        lines.push_back(line);
    }

    pub(crate) fn snapshot(&self) -> Vec<String> {
        let lines = self.lines.lock().unwrap_or_else(|e| e.into_inner());
        lines.iter().cloned().collect()
    }
}

pub(crate) unsafe extern "C" fn ak_log_callback(
    log_ctx: *mut c_void,
    _level: i32,
    text: *const c_char,
) {
    if log_ctx.is_null() || text.is_null() {
        return;
    }
    // SAFETY: LogCtx points at the Arc<LogBuffer> kept alive by the session.
    let buffer = unsafe { &*(log_ctx as *const LogBuffer) };
    // SAFETY: AppKernel passes a NUL-terminated string valid for this callback.
    let line = unsafe { CStr::from_ptr(text) }
        .to_string_lossy()
        .into_owned();
    buffer.push(line);
}

#[derive(Default)]
pub(crate) struct DiagCache {
    pub(crate) session_state: Option<AkSessionState>,
    pub(crate) stats: Option<AkSessionStats>,
    pub(crate) responses_observed: u64,
}

impl SessionInner {
    fn query_session_state_raw(&self) -> Result<AkSessionState, AkStatus> {
        self.backend.query_session_state(self.session_handle)
    }

    fn query_session_stats_raw(&self) -> Result<AkSessionStats, AkStatus> {
        self.backend.query_session_stats(self.session_handle)
    }

    pub(crate) fn refresh_diag(&self) {
        let state = self.query_session_state_raw().ok();
        let stats = self.query_session_stats_raw().ok();
        if state.is_none() && stats.is_none() {
            return;
        }
        let mut diag = self.diagnostics.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(state) = state {
            diag.session_state = Some(state);
        }
        if let Some(stats) = stats {
            diag.stats = Some(stats);
        }
    }

    pub(crate) fn session_state_text(&self) -> String {
        if self.closed() {
            return "lifecycle=closed".to_string();
        }
        match self.query_session_state_raw() {
            Ok(state) => {
                let mut diag = self.diagnostics.lock().unwrap_or_else(|e| e.into_inner());
                diag.session_state = Some(state);
                format_session_state_text(&state)
            }
            Err(_) => self.local_state_text().to_string(),
        }
    }

    pub(crate) fn stats(&self) -> SessionStats {
        let raw = match self.query_session_stats_raw() {
            Ok(stats) => {
                let mut diag = self.diagnostics.lock().unwrap_or_else(|e| e.into_inner());
                diag.stats = Some(stats);
                stats
            }
            Err(_) => AkSessionStats::default(),
        };
        let disk_count = self.disks.lock().unwrap_or_else(|e| e.into_inner()).len();
        SessionStats {
            heartbeat_sent: raw.HeartbeatSent,
            command_failures: raw.CommandFailures,
            protocol_failures: raw.ProtocolFailures,
            responses_queued: raw.ResponsesQueued,
            responses_dropped: raw.ResponsesDropped,
            session_notices_queued: raw.SessionNoticesQueued,
            session_notices_dropped: raw.SessionNoticesDropped,
            disk_count,
        }
    }

    pub(crate) fn component_version_snapshot(&self) -> ComponentVersionSnapshot {
        if let Ok(state) = self.query_session_state_raw() {
            return component_version_snapshot_from_parts(
                state.AppKernelVersionBe,
                state.KmdfVersionBe,
                state.KmdfMaxDisks,
            );
        }
        match self.backend.query_component_versions() {
            Ok(versions) => component_version_snapshot_from_versions(versions),
            Err(_) => ComponentVersionSnapshot::default(),
        }
    }
}

/// Query component versions and the driver max disk count without an open session.
pub fn query_component_version_snapshot() -> ComponentVersionSnapshot {
    match RealBackend.query_component_versions() {
        Ok(versions) => component_version_snapshot_from_versions(versions),
        Err(_) => ComponentVersionSnapshot::default(),
    }
}

fn component_version_snapshot_from_versions(
    versions: AkComponentVersions,
) -> ComponentVersionSnapshot {
    component_version_snapshot_from_parts(
        versions.AppKernelVersionBe,
        versions.KmdfVersionBe,
        versions.KmdfMaxDisks,
    )
}

fn component_version_snapshot_from_parts(
    appkernel_version_be: u32,
    kmdf_version_be: u32,
    max_disk_count: u32,
) -> ComponentVersionSnapshot {
    ComponentVersionSnapshot {
        appkernel_version_text: format_version_text(appkernel_version_be),
        driver_version_text: format_version_text(kmdf_version_be),
        max_disk_count,
    }
}
pub(crate) fn format_session_state_text(state: &AkSessionState) -> String {
    let lifecycle = match state.Lifecycle {
        value if value == AkLifecycleState::Init as i32 => "init",
        value if value == AkLifecycleState::Starting as i32 => "starting",
        value if value == AkLifecycleState::Running as i32 => "running",
        value if value == AkLifecycleState::Removing as i32 => "removing",
        value if value == AkLifecycleState::Closing as i32 => "closing",
        value if value == AkLifecycleState::Closed as i32 => "closed",
        value if value == AkLifecycleState::Broken as i32 => "broken",
        _ => "unknown",
    };
    format!(
        "lifecycle={} session_id={} heartbeat={} transport={} disks={} appkernel_version={} kmdf_version={} last_error=0x{:08X}",
        lifecycle,
        state.SessionId,
        state.HeartbeatRunning != 0,
        state.TransportReady != 0,
        state.DiskCount,
        format_version_text(state.AppKernelVersionBe),
        format_version_text(state.KmdfVersionBe),
        state.LastError as u32
    )
}

pub(crate) fn format_version_text(version_be: u32) -> String {
    if version_be == 0 {
        return String::new();
    }
    format!(
        "{}.{}.{}.{}",
        (version_be >> 24) & 0xff,
        (version_be >> 16) & 0xff,
        (version_be >> 8) & 0xff,
        version_be & 0xff
    )
}

pub(crate) fn captured_micros() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|duration| duration.as_micros() as u64)
        .unwrap_or(0)
}

#[derive(Clone)]
pub struct BackendDiagnosticHandle {
    session: Weak<SessionInner>,
}

impl BackendDiagnosticHandle {
    pub(crate) fn new(session: Weak<SessionInner>) -> Self {
        Self { session }
    }

    /// Try to capture a complete diagnostic snapshot without blocking.
    pub fn try_snapshot(&self) -> Option<BackendDiagnosticSnapshot> {
        let session = self.session.upgrade()?;
        let queue = session.events.try_lock().ok()?;
        let disks = session.disks.try_lock().ok()?;
        let diag = session.diagnostics.try_lock().ok()?;
        let mut disk_running_count = 0usize;
        let mut pending_total = 0usize;
        for disk in disks.values() {
            let state = disk.state.try_lock().ok()?;
            if state.lifecycle.running() {
                disk_running_count += 1;
            }
            pending_total += state.staging.pending_fragments();
        }
        let mut snapshot = BackendDiagnosticSnapshot {
            captured_micros: captured_micros(),
            session_available: true,
            session_open: session.is_open(),
            session_state_text: String::new(),
            session_id: 0,
            heartbeat_running: false,
            transport_ready: false,
            session_last_error: 0,
            closing: !session.is_open(),
            broken: session.is_broken(),
            stop_requested: !session.is_open(),
            event_queue_available: true,
            event_queue_depth: queue.events.len(),
            event_queue_capacity: queue.capacity,
            disk_map_available: true,
            disk_count: disks.len(),
            disk_running_count,
            pending_write_fragments_total: pending_total,
            appkernel_stats_available: false,
            heartbeat_sent: 0,
            command_failures: 0,
            protocol_failures: 0,
            responses_queued: 0,
            responses_dropped: 0,
            session_notices_queued: 0,
            session_notices_dropped: 0,
            responses_observed: diag.responses_observed,
        };
        if let Some(state) = diag.session_state.filter(|_| session.is_open()) {
            snapshot.session_state_text = format_session_state_text(&state);
            snapshot.session_id = state.SessionId;
            snapshot.heartbeat_running = state.HeartbeatRunning != 0;
            snapshot.transport_ready = state.TransportReady != 0;
            snapshot.session_last_error = state.LastError;
        } else {
            snapshot.session_state_text = session.local_state_text().to_string();
        }
        if let Some(stats) = diag.stats {
            snapshot.appkernel_stats_available = true;
            snapshot.heartbeat_sent = stats.HeartbeatSent;
            snapshot.command_failures = stats.CommandFailures;
            snapshot.protocol_failures = stats.ProtocolFailures;
            snapshot.responses_queued = stats.ResponsesQueued;
            snapshot.responses_dropped = stats.ResponsesDropped;
            snapshot.session_notices_queued = stats.SessionNoticesQueued;
            snapshot.session_notices_dropped = stats.SessionNoticesDropped;
        }
        Some(snapshot)
    }

    /// Probe the disk currently spending the longest time in an `AppKernel` wait stage.
    pub fn try_worst_disk_wait_state(&self) -> Option<DiskWaitSnapshot> {
        let session = self.session.upgrade()?;
        let handles: Vec<u32> = {
            let disks = session.disks.try_lock().ok()?;
            let mut handles = Vec::new();
            for disk in disks.values() {
                let state = disk.state.try_lock().ok()?;
                if let Some(handle) = state.lifecycle.handle() {
                    handles.push(handle);
                }
            }
            handles
        };
        let mut worst_candidate: Option<DiskWaitSnapshot> = None;
        for handle in handles {
            let Ok(state) = session.backend.query_disk_wait_state(handle) else {
                continue;
            };
            if state.Stage == AkDiskWaitStage::Idle as i32 {
                continue;
            }
            let candidate = DiskWaitSnapshot {
                stage: state.Stage,
                disk_handle: state.DiskHandle,
                client_token: state.ClientToken,
                generation: state.Generation,
                stage_start_tick: state.StageStartTick,
                stage_elapsed_ms: state.StageElapsedMs,
                host_callbacks_active: state.HostCallbacksActive,
                workers_total: state.WorkersTotal,
                workers_remaining: state.WorkersRemaining,
            };
            let replace = worst_candidate
                .as_ref()
                .is_none_or(|best| candidate.stage_elapsed_ms > best.stage_elapsed_ms);
            if replace {
                worst_candidate = Some(candidate);
            }
        }
        worst_candidate
    }
}
