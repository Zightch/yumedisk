use std::collections::{BTreeMap, VecDeque};
use std::sync::atomic::Ordering;
use std::sync::{Arc, Mutex, RwLock, TryLockError, Weak};

use crate::appkernel;
use crate::types;

use super::format::make_empty_disk_state;
use super::model::{DiskRuntime, Inner};

/// A weak, non-blocking diagnostic view of a backend context.
///
/// The handle does not keep the backend, AppKernel session or disk runtimes
/// alive.  It is intended to be retained by an external diagnostic provider
/// and queried from a separate thread while normal I/O is in progress.
#[derive(Debug, Clone)]
pub struct BackendDiagnosticHandle {
    pub(super) inner: Weak<Inner>,
}

impl BackendDiagnosticHandle {
    pub fn try_snapshot(&self) -> types::BackendDiagnosticSnapshot {
        let Some(inner) = self.inner.upgrade() else {
            return types::BackendDiagnosticSnapshot::default();
        };

        let mut snapshot = types::BackendDiagnosticSnapshot {
            captured_micros: diagnostic_clock_micros(),
            stop_requested: inner.stop.load(Ordering::Acquire),
            ..types::BackendDiagnosticSnapshot::default()
        };

        match inner.open_succeeded.try_lock() {
            Ok(open_succeeded) => {
                snapshot.open_state_available = true;
                snapshot.open_succeeded = *open_succeeded;
            }
            Err(TryLockError::WouldBlock) => {}
            Err(TryLockError::Poisoned(error)) => {
                snapshot.open_state_available = true;
                snapshot.open_succeeded = *error.into_inner();
            }
        }

        match inner.open_status.try_lock() {
            Ok(open_status) => snapshot.open_status = *open_status,
            Err(TryLockError::WouldBlock) => {}
            Err(TryLockError::Poisoned(error)) => {
                snapshot.open_status = *error.into_inner();
            }
        }

        match inner.open_win32_error.try_lock() {
            Ok(open_win32_error) => snapshot.open_win32_error = *open_win32_error,
            Err(TryLockError::WouldBlock) => {}
            Err(TryLockError::Poisoned(error)) => {
                snapshot.open_win32_error = *error.into_inner();
            }
        }

        match inner.session.try_lock() {
            Ok(session) => {
                snapshot.session_available = true;
                snapshot.session_open = *session != 0;
                if *session != 0 {
                    let session_ptr = *session as appkernel::AkSessionHandle;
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
                    // SAFETY: the session guard prevents BackendContext::close
                    // from closing this AppKernel session during this short query.
                    let status =
                        unsafe { appkernel::AkQuerySessionState(session_ptr, &mut session_state) };
                    if status == appkernel::AK_STATUS_SUCCESS {
                        snapshot.session_state = session_state.lifecycle as u8;
                        snapshot.heartbeat_running = session_state.heartbeat_running != 0;
                        snapshot.transport_ready = session_state.transport_ready != 0;
                        snapshot.session_id = session_state.session_id;
                        snapshot.session_last_error = session_state.last_error;
                    } else if status == appkernel::AK_STATUS_NOT_FOUND {
                        /* 句柄已被 AkClose retire，但本地还没清 session：对诊断
                           而言这就是“已关闭”，不是错误。 */
                        snapshot.session_open = false;
                        snapshot.session_state =
                            appkernel::AkLifecycleState::Closed as u8;
                        snapshot.heartbeat_running = false;
                        snapshot.transport_ready = false;
                    } else {
                        snapshot.session_last_error = status;
                    }

                    let mut session_stats = appkernel::AkSessionStats::default();
                    // SAFETY: the same session guard keeps the handle valid.
                    let stats_status =
                        unsafe { appkernel::AkQuerySessionStats(session_ptr, &mut session_stats) };
                    if stats_status == appkernel::AK_STATUS_SUCCESS {
                        snapshot.appkernel_stats_available = true;
                        snapshot.heartbeat_sent = session_stats.heartbeat_sent;
                        snapshot.command_failures = session_stats.command_failures;
                        snapshot.protocol_failures = session_stats.protocol_failures;
                        snapshot.responses_queued = session_stats.responses_queued;
                        snapshot.responses_dropped = session_stats.responses_dropped;
                        snapshot.session_notices_queued = session_stats.session_notices_queued;
                        snapshot.session_notices_dropped = session_stats.session_notices_dropped;
                    } else if stats_status != appkernel::AK_STATUS_NOT_FOUND
                        && snapshot.session_last_error == 0
                    {
                        snapshot.session_last_error = stats_status;
                    }
                }
            }
            Err(TryLockError::WouldBlock) => {}
            Err(TryLockError::Poisoned(error)) => {
                snapshot.session_available = true;
                snapshot.session_open = *error.into_inner() != 0;
            }
        }

        fill_backend_queues_and_disks(&inner, &mut snapshot);
        snapshot
    }

    /// Worst (longest-running) invariant-wait stage across registered disks.
    /// Diagnostic only: try-locks only, returns None when the map or a runtime
    /// is busy, and never waits behind a hung teardown.
    pub fn try_worst_disk_wait_state(&self) -> Option<types::ManagedDiskWaitSnapshot> {
        let inner = self.inner.upgrade()?;
        let runtimes = match inner.disk_runtimes.try_lock() {
            Ok(runtimes) => runtimes,
            Err(TryLockError::WouldBlock) => return None,
            Err(TryLockError::Poisoned(error)) => error.into_inner(),
        };

        let mut worst: Option<types::ManagedDiskWaitSnapshot> = None;
        for runtime in runtimes.values() {
            let runtime = match runtime.try_read() {
                Ok(runtime) => runtime,
                Err(TryLockError::WouldBlock) => continue,
                Err(TryLockError::Poisoned(error)) => error.into_inner(),
            };
            if runtime.lifecycle.handle == 0 {
                continue;
            }

            let mut state = appkernel::AkDiskWaitState::default();
            // SAFETY: the runtime read guard keeps the registered handle valid
            // for the duration of this non-blocking query.
            let status = unsafe {
                appkernel::AkQueryDiskWaitState(
                    runtime.lifecycle.handle as appkernel::AkDiskHandle,
                    &mut state,
                )
            };
            if status != appkernel::AK_STATUS_SUCCESS || state.stage == 0 {
                continue;
            }

            let snapshot = types::ManagedDiskWaitSnapshot {
                target_id: state.client_token,
                stage: state.stage,
                generation: state.generation,
                elapsed_ms: state.stage_elapsed_ms,
                host_callbacks_active: state.host_callbacks_active,
                workers_total: state.workers_total,
                workers_remaining: state.workers_remaining,
            };
            if worst.is_none_or(|current| snapshot.elapsed_ms > current.elapsed_ms) {
                worst = Some(snapshot);
            }
        }
        worst
    }
}

pub(super) fn fill_backend_queues_and_disks(
    inner: &Inner,
    snapshot: &mut types::BackendDiagnosticSnapshot,
) {
    fill_queue_depth(
        &inner.disk_responses,
        &mut snapshot.response_queue_available,
        &mut snapshot.response_queue_depth,
    );
    fill_queue_depth(
        &inner.disk_events,
        &mut snapshot.event_queue_available,
        &mut snapshot.event_queue_depth,
    );
    fill_queue_depth(
        &inner.session_notices,
        &mut snapshot.session_notice_queue_available,
        &mut snapshot.session_notice_queue_depth,
    );

    match inner.disk_runtimes.try_lock() {
        Ok(runtimes) => fill_disk_runtime_counts(&runtimes, snapshot),
        Err(TryLockError::WouldBlock) => {}
        Err(TryLockError::Poisoned(error)) => {
            fill_disk_runtime_counts(&error.into_inner(), snapshot)
        }
    }
}

pub(super) fn fill_queue_depth<T>(
    queue: &Mutex<VecDeque<T>>,
    available: &mut bool,
    depth: &mut u32,
) {
    match queue.try_lock() {
        Ok(queue) => {
            *available = true;
            *depth = u32::try_from(queue.len()).unwrap_or(u32::MAX);
        }
        Err(TryLockError::WouldBlock) => {}
        Err(TryLockError::Poisoned(error)) => {
            *available = true;
            *depth = u32::try_from(error.into_inner().len()).unwrap_or(u32::MAX);
        }
    }
}

pub(super) fn fill_disk_runtime_counts(
    runtimes: &BTreeMap<u32, Arc<RwLock<DiskRuntime>>>,
    snapshot: &mut types::BackendDiagnosticSnapshot,
) {
    snapshot.disk_map_available = true;
    snapshot.disk_map_count = u32::try_from(runtimes.len()).unwrap_or(u32::MAX);
    for runtime in runtimes.values() {
        match runtime.try_read() {
            Ok(runtime) => {
                snapshot.disk_runtime_available_count =
                    snapshot.disk_runtime_available_count.saturating_add(1);
                if runtime.lifecycle.handle != 0 {
                    let mut state = make_empty_disk_state();
                    // SAFETY: the runtime read guard keeps the disk handle
                    // owned by this runtime for this short state query.
                    let status = unsafe {
                        appkernel::AkQueryDiskState(
                            runtime.lifecycle.handle as appkernel::AkDiskHandle,
                            &mut state,
                        )
                    };
                    if status == appkernel::AK_STATUS_SUCCESS
                        && matches!(state.lifecycle, appkernel::AkLifecycleState::Running)
                    {
                        snapshot.disk_running_count = snapshot.disk_running_count.saturating_add(1);
                    }
                }
            }
            Err(TryLockError::WouldBlock) => {
                snapshot.disk_runtime_unavailable_count =
                    snapshot.disk_runtime_unavailable_count.saturating_add(1);
            }
            Err(TryLockError::Poisoned(error)) => {
                let runtime = error.into_inner();
                snapshot.disk_runtime_available_count =
                    snapshot.disk_runtime_available_count.saturating_add(1);
                if runtime.lifecycle.handle != 0 {
                    let mut state = make_empty_disk_state();
                    // SAFETY: poisoned runtime still owns the handle; this is
                    // a best-effort diagnostic query.
                    let status = unsafe {
                        appkernel::AkQueryDiskState(
                            runtime.lifecycle.handle as appkernel::AkDiskHandle,
                            &mut state,
                        )
                    };
                    if status == appkernel::AK_STATUS_SUCCESS
                        && matches!(state.lifecycle, appkernel::AkLifecycleState::Running)
                    {
                        snapshot.disk_running_count = snapshot.disk_running_count.saturating_add(1);
                    }
                }
            }
        }
    }
}

pub(super) fn diagnostic_clock_micros() -> u64 {
    use std::sync::OnceLock;
    use std::time::Instant;

    static ORIGIN: OnceLock<Instant> = OnceLock::new();
    u64::try_from(ORIGIN.get_or_init(Instant::now).elapsed().as_micros()).unwrap_or(u64::MAX)
}
