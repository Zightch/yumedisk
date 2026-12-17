use std::sync::Arc;
use std::sync::Barrier;
use std::sync::Mutex;
use std::sync::RwLock;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc;
use std::thread;
use std::time::Duration;

use super::BackendContext;
use super::disks::AdoptOutcome;
use super::disks::RemoveError;
use super::disks::StopSettleOutcome;
use super::model::DiskRuntime;
use crate::appkernel;
use crate::error::BackendError;
use crate::media::Media;
use crate::types::DiskConfig;
use crate::types::ManagedDiskEventType;
use crate::types::ManagedDiskResponseType;

struct DummyMedia {
    size_bytes: u64,
    cache_busy: bool,
}

impl Media for DummyMedia {
    fn size_bytes(&self) -> u64 {
        self.size_bytes
    }

    fn read_locked(&self, _offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        buffer.fill(0);
        Ok(())
    }

    fn write_locked(&self, _offset: u64, _data: &[u8]) -> Result<(), BackendError> {
        Ok(())
    }

    fn cache_busy(&self) -> bool {
        self.cache_busy
    }
}

/// Media that records what an eject handed over, or fails the handover when
/// `fail` is set.
struct AdoptTestMedia {
    size_bytes: u64,
    fail: bool,
    adopted: Arc<Mutex<Vec<(u64, Vec<u8>)>>>,
}

impl Media for AdoptTestMedia {
    fn size_bytes(&self) -> u64 {
        self.size_bytes
    }

    fn read_locked(&self, _offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        buffer.fill(0);
        Ok(())
    }

    fn write_locked(&self, _offset: u64, _data: &[u8]) -> Result<(), BackendError> {
        Ok(())
    }

    fn adopt_pending(&self, writes: Vec<(u64, Vec<u8>)>) -> Result<usize, BackendError> {
        if self.fail {
            return Err(BackendError::InvalidParameter);
        }
        let count = writes.len();
        self.adopted
            .lock()
            .expect("adopted poisoned")
            .extend(writes);
        Ok(count)
    }
}

/// Media that records the normal write path used by a failed-stop rollback.
struct RollbackTestMedia {
    size_bytes: u64,
    fail_write: bool,
    writes: Arc<Mutex<Vec<(u64, Vec<u8>)>>>,
}

impl Media for RollbackTestMedia {
    fn size_bytes(&self) -> u64 {
        self.size_bytes
    }

    fn read_locked(&self, _offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        buffer.fill(0);
        Ok(())
    }

    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError> {
        if self.fail_write {
            return Err(BackendError::InvalidParameter);
        }
        self.writes
            .lock()
            .expect("writes poisoned")
            .push((offset, data.to_vec()));
        Ok(())
    }
}

/// Media that records whether the cold-eject path discarded its pending cache.
struct DiscardTestMedia {
    size_bytes: u64,
    discarded: Arc<AtomicBool>,
}

impl Media for DiscardTestMedia {
    fn size_bytes(&self) -> u64 {
        self.size_bytes
    }

    fn read_locked(&self, _offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        buffer.fill(0);
        Ok(())
    }

    fn write_locked(&self, _offset: u64, _data: &[u8]) -> Result<(), BackendError> {
        Ok(())
    }

    fn discard_pending(&self) {
        self.discarded.store(true, Ordering::Release);
    }
}

/// Media whose `discard_pending` blocks until the test releases it, so a
/// second `close()` caller can be observed waiting for the owner. Close is a
/// discard path, not an adopt path.
struct BlockingDiscardMedia {
    size_bytes: u64,
    started: Arc<Mutex<mpsc::Sender<()>>>,
    release: Arc<Mutex<mpsc::Receiver<()>>>,
    discarded: Arc<AtomicBool>,
}

impl Media for BlockingDiscardMedia {
    fn size_bytes(&self) -> u64 {
        self.size_bytes
    }

    fn read_locked(&self, _offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        buffer.fill(0);
        Ok(())
    }

    fn write_locked(&self, _offset: u64, _data: &[u8]) -> Result<(), BackendError> {
        Ok(())
    }

    fn discard_pending(&self) {
        let _ = self.started.lock().expect("started poisoned").send(());
        let _ = self.release.lock().expect("release poisoned").recv();
        self.discarded.store(true, Ordering::Release);
    }
}

struct FakeOpenSessionGuard<'a> {
    context: &'a BackendContext,
}

impl Drop for FakeOpenSessionGuard<'_> {
    fn drop(&mut self) {
        *self.inner_session_guard() = 0;
    }
}

impl FakeOpenSessionGuard<'_> {
    fn inner_session_guard(&self) -> std::sync::MutexGuard<'_, usize> {
        self.context.inner.session.lock().expect("session poisoned")
    }
}

fn open_fake_session(context: &BackendContext) -> FakeOpenSessionGuard<'_> {
    *context.inner.session.lock().expect("session poisoned") = 1;
    FakeOpenSessionGuard { context }
}

fn insert_test_runtime(
    context: &BackendContext,
    device_id: u32,
    handle: usize,
) -> Arc<RwLock<DiskRuntime>> {
    let disk_config = DiskConfig {
        device_id: Some(device_id),
        disk_size_bytes: 4096,
        ..DiskConfig::default()
    };
    let runtime = Arc::new(RwLock::new(DiskRuntime::new(
        Arc::clone(&context.inner),
        &disk_config,
        device_id,
    )));
    runtime
        .write()
        .expect("disk runtime poisoned")
        .lifecycle
        .handle = handle;
    context.insert_disk_runtime(Arc::clone(&runtime));
    runtime
}

fn stage_test_write(
    runtime: &Arc<RwLock<DiskRuntime>>,
    event_id: u64,
    total_seq: u32,
    seq: u32,
    offset_bytes: u64,
    payload: &[u8],
) {
    let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
    let disk_size_bytes = runtime_guard.metadata.disk_size_bytes;
    let op = appkernel::AkWriteOp {
        disk_runtime_id: 0,
        event_id,
        seq,
        total_seq,
        lba: offset_bytes / 512,
        offset_bytes,
        byte_offset_in_write: 0,
        data_length: payload.len() as u32,
        flags: 0,
    };
    runtime_guard
        .staging
        .stage_write_locked(&op, payload.to_vec(), 0, payload.len(), disk_size_bytes)
        .expect("stage_write should succeed");
    *runtime_guard
        .backlog
        .pending
        .lock()
        .expect("staging backlog poisoned") += 1;
}

#[test]
fn find_first_free_device_id_starts_at_one() {
    let context = BackendContext::new();
    assert_eq!(context.find_first_free_device_id(), Some(1));
}

#[test]
fn session_config_roundtrip() {
    let context = BackendContext::new();
    let config = context.session_config();
    assert_eq!(config.heartbeat_interval_ms, 1000);
    assert_eq!(config.initial_response_queue_capacity, 1024);
    assert_eq!(config.initial_session_notice_queue_capacity, 1024);
}

#[test]
fn diagnostic_snapshot_is_bounded_for_a_closed_backend() {
    let context = BackendContext::new();
    let snapshot = context.diagnostic_handle().try_snapshot();

    assert!(snapshot.session_available);
    assert!(!snapshot.session_open);
    assert!(snapshot.open_state_available);
    assert!(!snapshot.stop_requested);
    assert!(snapshot.response_queue_available);
    assert!(snapshot.event_queue_available);
    assert!(snapshot.session_notice_queue_available);
    assert!(snapshot.disk_map_available);
    assert_eq!(snapshot.disk_map_count, 0);
    assert!(!snapshot.appkernel_stats_available);
}

#[test]
fn diagnostic_snapshot_marks_contended_state_unavailable() {
    let context = BackendContext::new();
    let runtime = insert_test_runtime(&context, 4, 0);
    let _response_guard = context
        .inner
        .disk_responses
        .lock()
        .expect("disk_responses poisoned");
    let _runtime_guard = runtime.write().expect("disk runtime poisoned");

    let snapshot = context.diagnostic_handle().try_snapshot();

    assert!(!snapshot.response_queue_available);
    assert!(snapshot.event_queue_available);
    assert!(snapshot.disk_map_available);
    assert_eq!(snapshot.disk_map_count, 1);
    assert_eq!(snapshot.disk_runtime_available_count, 0);
    assert_eq!(snapshot.disk_runtime_unavailable_count, 1);
}

#[test]
fn snapshot_reports_a_disk_that_is_still_creating() {
    let context = BackendContext::new();
    let runtime = insert_test_runtime(&context, 9, 0);
    runtime
        .write()
        .expect("disk runtime poisoned")
        .lifecycle
        .creating = true;

    let snapshot = context
        .snapshot_managed_disks()
        .into_iter()
        .find(|snapshot| snapshot.device_id == 9)
        .expect("creating disk should be visible");

    assert_eq!(snapshot.lifecycle_text, "creating");
    assert!(!snapshot.online);
}

#[test]
fn create_disk_requires_open_session() {
    let context = BackendContext::new();
    let disk_config = DiskConfig {
        disk_size_bytes: 4096,
        ..DiskConfig::default()
    };
    let mut error = String::new();
    let ok = context.create_managed_disk(
        disk_config,
        Box::new(DummyMedia {
            size_bytes: 4096,
            cache_busy: false,
        }),
        Some(&mut error),
    );
    assert!(!ok);
    assert_eq!(error, "session-not-open");
}

#[test]
fn create_acquires_create_gate_before_reading_session() {
    /* 回归：create 必须先进 `create_gate`，再读 `session`。否则 close 可以
       在两步之间完成并 `AkClose` 掉旧会话，open 再安装新会话，create 仍拿
       旧指针调用 `AkCreateDisk`。

       这里在 session 关闭（0）时持有 create_gate：旧实现会在门外先读到 0
       并立即返回 `session-not-open`；新实现必须先等门，放门之后才读会话。
       没有打开真实 AppKernel，所以返回前不会进 FFI。 */
    let context = BackendContext::new();
    let gate = context
        .inner
        .create_gate
        .lock()
        .expect("create gate poisoned");

    let (started_tx, started_rx) = mpsc::channel();
    let (done_tx, done_rx) = mpsc::channel();
    thread::scope(|scope| {
        scope.spawn(|| {
            started_tx.send(()).expect("signal create start");
            let disk_config = DiskConfig {
                disk_size_bytes: 4096,
                ..DiskConfig::default()
            };
            let mut error = String::new();
            let ok = context.create_managed_disk(
                disk_config,
                Box::new(DummyMedia {
                    size_bytes: 4096,
                    cache_busy: false,
                }),
                Some(&mut error),
            );
            let _ = done_tx.send((ok, error));
        });

        started_rx
            .recv_timeout(Duration::from_secs(2))
            .expect("create thread should start");

        assert!(
            done_rx.recv_timeout(Duration::from_millis(200)).is_err(),
            "create must wait for create_gate before reading session"
        );

        drop(gate);

        let (ok, error) = done_rx
            .recv_timeout(Duration::from_secs(2))
            .expect("create should finish once the gate is released");
        assert!(!ok);
        assert_eq!(error, "session-not-open");
    });
}

#[test]
fn snapshot_managed_disks_reports_media_cache_busy() {
    let context = BackendContext::new();
    let runtime = insert_test_runtime(&context, 7, 0);
    runtime
        .write()
        .expect("disk runtime poisoned")
        .media
        .instance = Some(Arc::new(DummyMedia {
        size_bytes: 4096,
        cache_busy: true,
    }));

    let snapshots = context.snapshot_managed_disks();
    assert_eq!(snapshots.len(), 1);
    assert!(snapshots[0].cache_busy);
}

#[test]
fn snapshot_managed_disks_reports_staged_writes() {
    let context = BackendContext::new();
    let runtime = insert_test_runtime(&context, 7, 0);
    {
        let guard = runtime.read().expect("disk runtime poisoned");
        *guard
            .backlog
            .pending
            .lock()
            .expect("staging backlog poisoned") = 3;
    }

    let snapshots = context.snapshot_managed_disks();
    assert_eq!(snapshots.len(), 1);
    assert_eq!(snapshots[0].pending_write_fragments, 3);
}

#[test]
fn adopt_moves_staged_records_into_media_and_clears_pending() {
    let context = BackendContext::new();
    let runtime = insert_test_runtime(&context, 7, 0);
    let adopted = Arc::new(Mutex::new(Vec::new()));
    runtime
        .write()
        .expect("disk runtime poisoned")
        .media
        .instance = Some(Arc::new(AdoptTestMedia {
        size_bytes: 4096,
        fail: false,
        adopted: Arc::clone(&adopted),
    }));
    stage_test_write(&runtime, 5, 2, 0, 0, &[1, 2, 3, 4]);
    stage_test_write(&runtime, 5, 2, 1, 2048, &[9, 9]);

    let outcome = context
        .adopt_managed_disk_staging(7, Duration::from_millis(200))
        .expect("adopt should succeed");

    assert_eq!(
        outcome,
        AdoptOutcome {
            accepted: 2,
            remaining: 0,
        }
    );
    assert_eq!(
        adopted.lock().expect("adopted poisoned").as_slice(),
        &[(0u64, vec![1u8, 2, 3, 4]), (2048u64, vec![9u8, 9])]
    );
    assert_eq!(
        context
            .make_managed_disk_snapshot(&runtime)
            .pending_write_fragments,
        0
    );
    assert!(
        !runtime
            .read()
            .expect("disk runtime poisoned")
            .staging
            .overlaps_locked(0, 4096)
    );
}

#[test]
fn adopt_failure_restores_records_and_keeps_pending() {
    let context = BackendContext::new();
    let runtime = insert_test_runtime(&context, 7, 0);
    let adopted = Arc::new(Mutex::new(Vec::new()));
    runtime
        .write()
        .expect("disk runtime poisoned")
        .media
        .instance = Some(Arc::new(AdoptTestMedia {
        size_bytes: 4096,
        fail: true,
        adopted: Arc::clone(&adopted),
    }));
    stage_test_write(&runtime, 5, 2, 0, 0, &[1, 2, 3, 4]);
    stage_test_write(&runtime, 5, 2, 1, 2048, &[9, 9]);

    let outcome = context.adopt_managed_disk_staging(7, Duration::from_millis(200));

    assert!(outcome.is_none());
    assert!(adopted.lock().expect("adopted poisoned").is_empty());
    assert!(
        runtime
            .read()
            .expect("disk runtime poisoned")
            .staging
            .overlaps_locked(0, 4096)
    );
    assert_eq!(
        *runtime
            .read()
            .expect("disk runtime poisoned")
            .backlog
            .pending
            .lock()
            .expect("staging backlog poisoned"),
        2
    );
}

#[test]
fn adopt_past_deadline_does_not_start_writeback_and_restores_records() {
    let context = BackendContext::new();
    let runtime = insert_test_runtime(&context, 7, 0);
    let adopted = Arc::new(Mutex::new(Vec::new()));
    runtime
        .write()
        .expect("disk runtime poisoned")
        .media
        .instance = Some(Arc::new(AdoptTestMedia {
        size_bytes: 4096,
        fail: false,
        adopted: Arc::clone(&adopted),
    }));
    stage_test_write(&runtime, 5, 2, 0, 0, &[1, 2, 3, 4]);

    /* 预算已经用光时不能开始阻塞写回：记录要原样留在 staging，媒体要放回
       runtime，否则会出现“驱动已判超时、宿主还在落盘”的过期 ack。 */
    let outcome = context.adopt_managed_disk_staging(7, Duration::ZERO);

    assert!(outcome.is_none());
    assert!(adopted.lock().expect("adopted poisoned").is_empty());
    let runtime_guard = runtime.read().expect("disk runtime poisoned");
    assert!(runtime_guard.staging.overlaps_locked(0, 4096));
    assert!(runtime_guard.media.instance.is_some());
    assert!(!runtime_guard
        .media_copy_active
        .load(std::sync::atomic::Ordering::Acquire));
    assert_eq!(
        *runtime_guard
            .backlog
            .pending
            .lock()
            .expect("staging backlog poisoned"),
        1
    );
}

#[test]
fn stop_rollback_writes_staging_through_normal_path_and_restores_media() {
    let context = BackendContext::new();
    let runtime = insert_test_runtime(&context, 7, 0);
    let writes = Arc::new(Mutex::new(Vec::new()));
    runtime
        .write()
        .expect("disk runtime poisoned")
        .media
        .instance = Some(Arc::new(RollbackTestMedia {
        size_bytes: 4096,
        fail_write: false,
        writes: Arc::clone(&writes),
    }));
    stage_test_write(&runtime, 5, 2, 0, 0, &[1, 2, 3, 4]);
    stage_test_write(&runtime, 5, 2, 1, 2048, &[9, 9]);

    let pending = context
        .take_managed_disk_staging(7, Duration::from_millis(200))
        .expect("staging should be taken");
    assert!(runtime
        .read()
        .expect("disk runtime poisoned")
        .media
        .instance
        .is_none());
    assert!(runtime
        .read()
        .expect("disk runtime poisoned")
        .media_copy_active
        .load(Ordering::Acquire));

    pending.rollback(&context);

    assert_eq!(
        writes.lock().expect("writes poisoned").as_slice(),
        &[(0u64, vec![1u8, 2, 3, 4]), (2048u64, vec![9u8, 9])]
    );
    let runtime_guard = runtime.read().expect("disk runtime poisoned");
    assert!(runtime_guard.media.instance.is_some());
    assert!(!runtime_guard.media_copy_active.load(Ordering::Acquire));
    assert!(!runtime_guard.staging.overlaps_locked(0, 4096));
    assert_eq!(
        *runtime_guard
            .backlog
            .pending
            .lock()
            .expect("staging backlog poisoned"),
        0
    );
}

#[test]
fn stop_rollback_write_failure_restores_records_and_media() {
    let context = BackendContext::new();
    let runtime = insert_test_runtime(&context, 7, 0);
    let writes = Arc::new(Mutex::new(Vec::new()));
    runtime
        .write()
        .expect("disk runtime poisoned")
        .media
        .instance = Some(Arc::new(RollbackTestMedia {
        size_bytes: 4096,
        fail_write: true,
        writes: Arc::clone(&writes),
    }));
    stage_test_write(&runtime, 5, 2, 0, 0, &[1, 2, 3, 4]);
    stage_test_write(&runtime, 5, 2, 1, 2048, &[9, 9]);

    let pending = context
        .take_managed_disk_staging(7, Duration::from_millis(200))
        .expect("staging should be taken");
    pending.rollback(&context);

    assert!(writes.lock().expect("writes poisoned").is_empty());
    let runtime_guard = runtime.read().expect("disk runtime poisoned");
    assert!(runtime_guard.media.instance.is_some());
    assert!(!runtime_guard.media_copy_active.load(Ordering::Acquire));
    assert!(runtime_guard.staging.overlaps_locked(0, 4096));
    assert_eq!(
        *runtime_guard
            .backlog
            .pending
            .lock()
            .expect("staging backlog poisoned"),
        2
    );
}

#[test]
fn stop_request_then_stop_result_failure_rolls_back_and_keeps_mounted_context() {
    let context = BackendContext::new();
    let runtime = insert_test_runtime(&context, 7, 0);
    let writes = Arc::new(Mutex::new(Vec::new()));
    runtime
        .write()
        .expect("disk runtime poisoned")
        .media
        .instance = Some(Arc::new(RollbackTestMedia {
        size_bytes: 4096,
        fail_write: false,
        writes: Arc::clone(&writes),
    }));
    stage_test_write(&runtime, 5, 1, 0, 0, &[1, 2, 3, 4]);
    let disk_ctx = Arc::as_ptr(&runtime) as *mut std::ffi::c_void;
    let request = appkernel::AkDiskEvent {
        event_type: appkernel::AkDiskEventType::StopRequest,
        disk_runtime_id: 1,
        flags: 4,
        status: 0,
    };

    let result = unsafe { super::callbacks::host_on_disk_event(disk_ctx, &request) };
    assert_eq!(result, appkernel::AkEventResult::Handled as i32);
    assert!(runtime
        .read()
        .expect("disk runtime poisoned")
        .media
        .instance
        .is_none());
    assert_eq!(
        context
            .inner
            .pending_stops
            .lock()
            .expect("pending stops poisoned")
            .len(),
        1
    );

    let result_event = appkernel::AkDiskEvent {
        event_type: appkernel::AkDiskEventType::StopResult,
        disk_runtime_id: 1,
        flags: 4,
        status: appkernel::AK_STATUS_UNSUCCESSFUL,
    };
    let result = unsafe { super::callbacks::host_on_disk_event(disk_ctx, &result_event) };
    assert_eq!(result, appkernel::AkEventResult::Handled as i32);

    let deadline = std::time::Instant::now() + Duration::from_secs(2);
    loop {
        let guard = runtime.read().expect("disk runtime poisoned");
        if guard.media.instance.is_some()
            && !guard.media_copy_active.load(Ordering::Acquire)
            && context
                .inner
                .pending_stops
                .lock()
                .expect("pending stops poisoned")
                .is_empty()
        {
            break;
        }
        drop(guard);
        assert!(
            std::time::Instant::now() < deadline,
            "rollback should restore media"
        );
        thread::sleep(Duration::from_millis(5));
    }

    assert_eq!(
        writes.lock().expect("writes poisoned").as_slice(),
        &[(0u64, vec![1u8, 2, 3, 4])]
    );
    let snapshot = context.make_managed_disk_snapshot(&runtime);
    assert_eq!(snapshot.pending_write_fragments, 0);

    let event_types: Vec<_> = std::iter::from_fn(|| {
        context
            .poll_managed_disk_event()
            .map(|event| event.event_type)
    })
    .collect();
    assert_eq!(
        event_types,
        vec![
            ManagedDiskEventType::StopPending,
            ManagedDiskEventType::StopResult
        ]
    );
}

#[test]
fn stop_request_then_stop_result_success_adopts_staging() {
    let context = BackendContext::new();
    let runtime = insert_test_runtime(&context, 7, 0);
    let adopted = Arc::new(Mutex::new(Vec::new()));
    runtime
        .write()
        .expect("disk runtime poisoned")
        .media
        .instance = Some(Arc::new(AdoptTestMedia {
        size_bytes: 4096,
        fail: false,
        adopted: Arc::clone(&adopted),
    }));
    stage_test_write(&runtime, 5, 1, 0, 0, &[7, 8]);
    let disk_ctx = Arc::as_ptr(&runtime) as *mut std::ffi::c_void;
    let request = appkernel::AkDiskEvent {
        event_type: appkernel::AkDiskEventType::StopRequest,
        disk_runtime_id: 1,
        flags: 9,
        status: 0,
    };
    assert_eq!(
        unsafe { super::callbacks::host_on_disk_event(disk_ctx, &request) },
        appkernel::AkEventResult::Handled as i32
    );
    assert!(adopted.lock().expect("adopted poisoned").is_empty());

    let result_event = appkernel::AkDiskEvent {
        event_type: appkernel::AkDiskEventType::StopResult,
        disk_runtime_id: 1,
        flags: 9,
        status: appkernel::AK_STATUS_SUCCESS,
    };
    assert_eq!(
        unsafe { super::callbacks::host_on_disk_event(disk_ctx, &result_event) },
        appkernel::AkEventResult::Handled as i32
    );

    let deadline = std::time::Instant::now() + Duration::from_secs(2);
    loop {
        let guard = runtime.read().expect("disk runtime poisoned");
        if guard.media.instance.is_some()
            && !guard.media_copy_active.load(Ordering::Acquire)
            && context
                .inner
                .pending_stops
                .lock()
                .expect("pending stops poisoned")
                .is_empty()
        {
            break;
        }
        drop(guard);
        assert!(
            std::time::Instant::now() < deadline,
            "adoption should restore media"
        );
        thread::sleep(Duration::from_millis(5));
    }

    assert_eq!(
        adopted.lock().expect("adopted poisoned").as_slice(),
        &[(0u64, vec![7u8, 8])]
    );
    assert_eq!(
        context
            .make_managed_disk_snapshot(&runtime)
            .pending_write_fragments,
        0
    );
}

#[test]
fn close_restores_pending_stop_preparation_before_discard() {
    let context = BackendContext::new();
    let runtime = insert_test_runtime(&context, 7, 0);
    let writes = Arc::new(Mutex::new(Vec::new()));
    runtime
        .write()
        .expect("disk runtime poisoned")
        .media
        .instance = Some(Arc::new(RollbackTestMedia {
        size_bytes: 4096,
        fail_write: false,
        writes,
    }));
    stage_test_write(&runtime, 5, 1, 0, 0, &[1, 2, 3, 4]);

    let pending = context
        .take_managed_disk_staging(7, Duration::from_millis(200))
        .expect("staging should be taken");
    context
        .inner
        .pending_stops
        .lock()
        .expect("pending stops poisoned")
        .insert(
            7,
            super::disks::PendingStop {
                attempt: 3,
                pending,
            },
        );

    context.discard_pending_stops_for_close();

    assert!(context
        .inner
        .pending_stops
        .lock()
        .expect("pending stops poisoned")
        .is_empty());
    let runtime_guard = runtime.read().expect("disk runtime poisoned");
    assert!(runtime_guard.media.instance.is_some());
    assert!(!runtime_guard.media_copy_active.load(Ordering::Acquire));
    assert!(runtime_guard.staging.overlaps_locked(0, 4096));
}

#[test]
fn remove_managed_disk_with_media_adopts_staged_records() {
    let context = BackendContext::new();
    let _session = open_fake_session(&context);
    let runtime = insert_test_runtime(&context, 7, 0);
    let adopted = Arc::new(Mutex::new(Vec::new()));
    runtime
        .write()
        .expect("disk runtime poisoned")
        .media
        .instance = Some(Arc::new(AdoptTestMedia {
        size_bytes: 4096,
        fail: false,
        adopted: Arc::clone(&adopted),
    }));
    stage_test_write(&runtime, 5, 2, 0, 0, &[1, 2, 3, 4]);
    stage_test_write(&runtime, 5, 2, 1, 2048, &[9, 9]);

    let mut error = String::new();
    let media = context
        .remove_managed_disk_with_media(7, Some(&mut error))
        .expect("removal should succeed")
        .expect("removal should hand the media back");

    /* 应用侧拔盘/删盘必须和 close 一样接管已 ack 未提交的记录，不能静默
       丢掉。 */
    assert!(error.is_empty());
    assert_eq!(
        adopted.lock().expect("adopted poisoned").as_slice(),
        &[(0u64, vec![1u8, 2, 3, 4]), (2048u64, vec![9u8, 9])]
    );
    assert!(!context.disk_runtime_exists(7));
    assert!(!runtime
        .read()
        .expect("disk runtime poisoned")
        .staging
        .overlaps_locked(0, 4096));
    drop(media);
}

#[test]
fn cold_eject_discards_staging_and_media_cache() {
    let context = BackendContext::new();
    let _session = open_fake_session(&context);
    let runtime = insert_test_runtime(&context, 7, 0);
    let discarded = Arc::new(AtomicBool::new(false));
    runtime
        .write()
        .expect("disk runtime poisoned")
        .media
        .instance = Some(Arc::new(DiscardTestMedia {
        size_bytes: 4096,
        discarded: Arc::clone(&discarded),
    }));
    stage_test_write(&runtime, 5, 1, 0, 0, &[1, 2, 3, 4]);

    let media = context
        .cold_eject_managed_disk_with_media(7, None)
        .expect("cold eject should succeed")
        .expect("cold eject should hand the media back");

    assert!(discarded.load(Ordering::Acquire));
    assert!(!runtime
        .read()
        .expect("disk runtime poisoned")
        .staging
        .overlaps_locked(0, 4096));
    assert!(context
        .snapshot_log_lines()
        .iter()
        .any(|line| line.contains("cold eject discarded staged writes")));
    drop(media);
}

#[test]
fn remove_missing_device_is_ok_none() {
    let context = BackendContext::new();
    let _session = open_fake_session(&context);
    let mut error = String::new();

    let result = context.remove_managed_disk_with_media(42, Some(&mut error));

    assert!(matches!(result, Ok(None)));
    assert!(error.is_empty(), "already-gone devid must not set an error");
}

#[test]
fn remove_disk_creating_returns_error() {
    let context = BackendContext::new();
    let _session = open_fake_session(&context);
    let runtime = insert_test_runtime(&context, 9, 0x1000);
    runtime
        .write()
        .expect("disk runtime poisoned")
        .lifecycle
        .creating = true;

    let mut error = String::new();
    let result = context.remove_managed_disk_with_media(9, Some(&mut error));

    assert_eq!(result.err(), Some(RemoveError::DiskCreating));
    assert_eq!(error, "disk-creating");
    assert!(context.disk_runtime_exists(9));
}

#[test]
fn remove_without_open_session_returns_error() {
    let context = BackendContext::new();
    let mut error = String::new();

    let result = context.remove_managed_disk_with_media(7, Some(&mut error));

    assert_eq!(result.err(), Some(RemoveError::SessionNotOpen));
    assert_eq!(error, "session-not-open");
}

#[test]
fn remove_returns_ok_none_when_media_was_already_adopted_away() {
    let context = BackendContext::new();
    let _session = open_fake_session(&context);
    /* 介质实例已经被别的路径取走：拆除本身仍然成功，不能再报
       media-not-available。 */
    insert_test_runtime(&context, 7, 0x2000);

    let mut error = String::new();
    let result = context.remove_managed_disk_with_media(7, Some(&mut error));

    assert!(matches!(result, Ok(None)));
    assert!(error.is_empty());
    assert!(!context.disk_runtime_exists(7));
    assert!(context
        .snapshot_log_lines()
        .iter()
        .any(|line| line.contains("media=already-gone")));
}

#[test]
fn remove_all_treats_already_gone_disk_as_done() {
    let context = BackendContext::new();
    let _session = open_fake_session(&context);
    insert_test_runtime(&context, 7, 0x3000);

    context.remove_all_managed_disks_internal();

    assert!(!context.disk_runtime_exists(7));
    assert!(context
        .snapshot_log_lines()
        .iter()
        .any(|line| line.contains("media=already-gone")));
    assert!(context
        .snapshot_log_lines()
        .iter()
        .any(|line| line.contains("removedAll=true")));
}

#[test]
fn remove_all_clears_handle_when_removal_fails() {
    let context = BackendContext::new();
    /* 没有打开会话时逐盘拆除返回 SessionNotOpen；关闭路径必须记录失败，
       且不能把非零 handle 留在表里。 */
    let runtime = insert_test_runtime(&context, 11, 0x4000);

    context.remove_all_managed_disks_internal();

    assert!(context.disk_runtime_exists(11));
    assert_eq!(
        runtime
            .read()
            .expect("disk runtime poisoned")
            .lifecycle
            .handle,
        0
    );
    assert!(context
        .snapshot_log_lines()
        .iter()
        .any(|line| line.contains("removeAll failed") && line.contains("session-not-open")));
}

#[test]
fn concurrent_removals_hand_out_media_exactly_once() {
    let context = BackendContext::new();
    let _session = open_fake_session(&context);
    let runtime = insert_test_runtime(&context, 7, 0x5000);
    runtime
        .write()
        .expect("disk runtime poisoned")
        .media
        .instance = Some(Arc::new(DummyMedia {
        size_bytes: 4096,
        cache_busy: false,
    }));

    let barrier = Barrier::new(2);
    let results = thread::scope(|scope| {
        let mut handles = Vec::new();
        for _ in 0..2 {
            handles.push(scope.spawn(|| {
                barrier.wait();
                context.remove_managed_disk_with_media(7, None)
            }));
        }
        handles
            .into_iter()
            .map(|handle| handle.join().expect("removal thread should not panic"))
            .collect::<Vec<_>>()
    });

    let handed_out = results
        .iter()
        .filter(|result| matches!(result, Ok(Some(_))))
        .count();
    let already_gone = results
        .iter()
        .filter(|result| matches!(result, Ok(None)))
        .count();

    /* 只有一个调用者能拿到介质；另一个等到拆除完成后按 Ok(None) 收口，
       不会重复调用 AkRemoveDisk，也不会重复释放 media。 */
    assert_eq!(handed_out, 1);
    assert_eq!(already_gone, 1);
    assert!(!context.disk_runtime_exists(7));
}

#[test]
fn remove_waits_for_in_flight_media_copy_and_direct_writes() {
    let context = BackendContext::new();
    let _session = open_fake_session(&context);
    let runtime = insert_test_runtime(&context, 7, 0x6000);
    {
        let mut guard = runtime.write().expect("disk runtime poisoned");
        guard.media.instance = Some(Arc::new(DummyMedia {
            size_bytes: 4096,
            cache_busy: false,
        }));
        /* 模拟提交线程借出 media 和微端口仍持有直写目标。 */
        guard.media_copy_active.store(true, Ordering::Release);
        guard.direct_writes.store(1, Ordering::SeqCst);
    }

    let (done_tx, done_rx) = mpsc::channel();
    thread::scope(|scope| {
        scope.spawn(|| {
            let _ = context.remove_managed_disk_with_media(7, None);
            let _ = done_tx.send(());
        });

        assert!(
            done_rx
                .recv_timeout(Duration::from_millis(100))
                .is_err(),
            "removal must wait for the in-flight media copy"
        );

        runtime
            .write()
            .expect("disk runtime poisoned")
            .media_copy_active
            .store(false, Ordering::Release);

        assert!(
            done_rx
                .recv_timeout(Duration::from_millis(100))
                .is_err(),
            "removal must wait for handed-out direct write targets"
        );

        runtime
            .write()
            .expect("disk runtime poisoned")
            .direct_writes
            .store(0, Ordering::SeqCst);

        done_rx
            .recv_timeout(Duration::from_secs(2))
            .expect("removal must finish once ownership returns");
    });

    assert!(!context.disk_runtime_exists(7));
}

#[test]
fn concurrent_close_waits_for_owner_and_discards_once() {
    let context = Arc::new(BackendContext::new());
    let runtime = insert_test_runtime(&context, 7, 0);
    let discarded = Arc::new(AtomicBool::new(false));
    let (started_tx, started_rx) = mpsc::channel();
    let (release_tx, release_rx) = mpsc::channel();
    runtime
        .write()
        .expect("disk runtime poisoned")
        .media
        .instance = Some(Arc::new(BlockingDiscardMedia {
        size_bytes: 4096,
        started: Arc::new(Mutex::new(started_tx)),
        release: Arc::new(Mutex::new(release_rx)),
        discarded: Arc::clone(&discarded),
    }));
    stage_test_write(&runtime, 5, 1, 0, 0, &[7, 8, 9, 10]);

    let first = {
        let context = Arc::clone(&context);
        thread::spawn(move || context.close())
    };
    started_rx
        .recv_timeout(Duration::from_secs(2))
        .expect("first close should reach discard");

    /* 所有者卡在 media 的 Discard 里时，第二个 close 必须等它完成，不能跳过
       join 直接推进拆除。 */
    let (second_done_tx, second_done_rx) = mpsc::channel();
    let second = {
        let context = Arc::clone(&context);
        thread::spawn(move || {
            context.close();
            let _ = second_done_tx.send(());
        })
    };
    assert!(
        second_done_rx
            .recv_timeout(Duration::from_millis(150))
            .is_err(),
        "second close must wait for the first one"
    );

    release_tx.send(()).expect("release discard");
    first.join().expect("first close should not panic");
    second.join().expect("second close should not panic");

    assert!(discarded.load(Ordering::Acquire));
    assert!(!context
        .snapshot_log_lines()
        .iter()
        .any(|line| line.contains("media-not-available")));
}

#[test]
fn disk_event_log_uses_event_type_names() {
    assert_eq!(
        super::format::disk_event_type_to_text(appkernel::AkDiskEventType::DeviceRemoved),
        "DeviceRemoved"
    );
    assert_eq!(
        super::format::disk_event_type_to_text(appkernel::AkDiskEventType::StopRequest),
        "StopRequest"
    );
    assert_eq!(
        super::format::disk_event_type_to_text(appkernel::AkDiskEventType::StopResult),
        "StopResult"
    );
    assert_eq!(
        super::format::disk_event_type_to_text(appkernel::AkDiskEventType::Reserved0),
        "reserved0"
    );
}

#[test]
fn notify_data_changed_requires_open_session() {
    let context = BackendContext::new();
    let mut error = String::new();
    let ok = context.notify_managed_disk_data_changed(0, Some(&mut error));
    assert!(!ok);
    assert_eq!(error, "session-not-open");
}

#[test]
fn notify_data_changed_rejects_unknown_devid() {
    let context = BackendContext::new();
    let _guard = open_fake_session(&context);
    let mut error = String::new();
    let ok = context.notify_managed_disk_data_changed(3, Some(&mut error));
    assert!(!ok);
    assert_eq!(error, "devid-not-found");
}

#[test]
fn notify_data_changed_rejects_runtime_without_handle() {
    let context = BackendContext::new();
    let _guard = open_fake_session(&context);
    insert_test_runtime(&context, 7, 0);
    let mut error = String::new();
    let ok = context.notify_managed_disk_data_changed(7, Some(&mut error));
    assert!(!ok);
    assert_eq!(error, "disk-handle-not-ready");
}

#[test]
fn notify_data_changed_rejects_non_running_disk() {
    let context = BackendContext::new();
    let _guard = open_fake_session(&context);
    insert_test_runtime(&context, 11, 0x1000);

    let mut error = String::new();
    let ok = context.notify_managed_disk_data_changed_with(
        11,
        Some(&mut error),
        |_disk, out_state| {
            out_state.lifecycle = appkernel::AkLifecycleState::Removing;
            appkernel::AK_STATUS_SUCCESS
        },
        |_disk| panic!("notify should not run for non-running disk"),
    );
    assert!(!ok);
    assert_eq!(error, "disk-not-running(removing)");
}

#[test]
fn notify_data_changed_success_stays_single_disk_and_calls_notify_once() {
    let context = BackendContext::new();
    let _guard = open_fake_session(&context);
    insert_test_runtime(&context, 19, 0x2000);

    let queried = Mutex::new(Vec::new());
    let notified = Mutex::new(Vec::new());
    let mut error = String::new();
    let ok = context.notify_managed_disk_data_changed_with(
        19,
        Some(&mut error),
        |disk, out_state| {
            queried
                .lock()
                .expect("queried poisoned")
                .push(disk as usize);
            out_state.lifecycle = appkernel::AkLifecycleState::Running;
            appkernel::AK_STATUS_SUCCESS
        },
        |disk| {
            notified
                .lock()
                .expect("notified poisoned")
                .push(disk as usize);
            appkernel::AK_STATUS_SUCCESS
        },
    );
    assert!(ok);
    assert!(error.is_empty());
    assert_eq!(
        queried.lock().expect("queried poisoned").as_slice(),
        &[0x2000]
    );
    assert_eq!(
        notified.lock().expect("notified poisoned").as_slice(),
        &[0x2000]
    );
}

#[test]
fn notify_data_changed_failure_keeps_existing_staging_state() {
    let context = BackendContext::new();
    let _guard = open_fake_session(&context);
    let runtime = insert_test_runtime(&context, 23, 0x3000);

    {
        let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
        let disk_size_bytes = runtime_guard.metadata.disk_size_bytes;
        let op = appkernel::AkWriteOp {
            disk_runtime_id: 0,
            event_id: 99,
            seq: 0,
            total_seq: 1,
            lba: 0,
            offset_bytes: 0,
            byte_offset_in_write: 0,
            data_length: 4,
            flags: 0,
        };
        let status =
            runtime_guard
                .staging
                .stage_write_locked(&op, vec![1, 2, 3, 4], 0, 4, disk_size_bytes);
        assert!(status.is_ok());
    }

    let mut error = String::new();
    let ok = context.notify_managed_disk_data_changed_with(
        23,
        Some(&mut error),
        |_disk, out_state| {
            out_state.lifecycle = appkernel::AkLifecycleState::Running;
            appkernel::AK_STATUS_SUCCESS
        },
        |_disk| appkernel::AK_STATUS_UNSUCCESSFUL,
    );
    assert!(!ok);
    assert_eq!(error, "notify-data-changed-failed(0xC0000001)");

    let mut overlay = [0u8; 4];
    runtime
        .read()
        .expect("disk runtime poisoned")
        .staging
        .overlay_read_locked(0, &mut overlay);
    assert_eq!(overlay, [1, 2, 3, 4]);
}

#[test]
fn poll_managed_disk_response_returns_fifo_order() {
    let context = BackendContext::new();
    context.enqueue_disk_response(
        &appkernel::AkResponse {
            response_type: appkernel::AkResponseType::DiskOnline,
            disk_handle: 0,
            client_token: 3,
            disk_runtime_id: 44,
            event_id: 55,
            total_seq: 2,
            flags: 1,
            status: appkernel::AK_STATUS_SUCCESS,
        },
        3,
    );
    context.enqueue_disk_response(
        &appkernel::AkResponse {
            response_type: appkernel::AkResponseType::DiskRemoved,
            disk_handle: 0,
            client_token: 4,
            disk_runtime_id: 45,
            event_id: 56,
            total_seq: 3,
            flags: 2,
            status: appkernel::AK_STATUS_UNSUCCESSFUL,
        },
        4,
    );

    let first = context
        .poll_managed_disk_response()
        .expect("first response should exist");
    assert_eq!(
        first.response_type,
        ManagedDiskResponseType::DiskOnline
    );
    assert_eq!(first.device_id, 3);
    assert_eq!(first.event_id, 55);

    let second = context
        .poll_managed_disk_response()
        .expect("second response should exist");
    assert_eq!(
        second.response_type,
        ManagedDiskResponseType::DiskRemoved
    );
    assert_eq!(second.device_id, 4);
    assert_eq!(second.event_id, 56);

    assert!(context.poll_managed_disk_response().is_none());
}

#[test]
fn poll_managed_disk_event_returns_fifo_order() {
    let context = BackendContext::new();
    context.enqueue_disk_event(
        &appkernel::AkDiskEvent {
            event_type: appkernel::AkDiskEventType::Reserved0,
            disk_runtime_id: 101,
            flags: 1,
            status: appkernel::AK_STATUS_SUCCESS,
        },
        9,
    );

    let event = context
        .poll_managed_disk_event()
        .expect("event should exist");
    assert_eq!(event.event_type, ManagedDiskEventType::Reserved0);
    assert_eq!(event.device_id, 9);
    assert_eq!(event.disk_runtime_id, 101);
    assert_eq!(event.flags, 1);
    assert_eq!(event.status, appkernel::AK_STATUS_SUCCESS);
    assert!(context.poll_managed_disk_event().is_none());
}

#[test]
fn settle_stop_pending_reports_adopted_counts_and_attempt() {
    let mut reported = None;
    let outcome = super::settle_stop_pending_with(
        7,
        42,
        Duration::from_millis(200),
        |device_id, timeout| {
            assert_eq!(device_id, 7);
            assert_eq!(timeout, Duration::from_millis(200));
            Some((
                AdoptOutcome {
                    accepted: 3,
                    remaining: 1,
                },
                || {},
            ))
        },
        |device_id, status, adopted, remaining, attempt| {
            reported = Some((device_id, status, adopted, remaining, attempt));
            true
        },
    );

    assert_eq!(
        outcome,
        StopSettleOutcome::Adopted {
            accepted: 3,
            remaining: 1,
        }
    );
    assert_eq!(reported, Some((7, 0, 3, 1, 42)));
}

#[test]
fn settle_stop_pending_failure_reports_nonzero_status_and_rejects() {
    let mut reported = None;
    let outcome = super::settle_stop_pending_with(
        8,
        11,
        Duration::from_millis(200),
        |_device_id, _timeout| None::<(AdoptOutcome, fn())>,
        |device_id, status, adopted, remaining, attempt| {
            reported = Some((device_id, status, adopted, remaining, attempt));
            true
        },
    );

    assert_eq!(outcome, StopSettleOutcome::Rejected);
    assert_eq!(reported, Some((8, 1, 0, 0, 11)));
}

#[test]
fn settle_stop_pending_ack_failure_is_ack_lost() {
    let outcome = super::settle_stop_pending_with(
        9,
        5,
        Duration::from_millis(200),
        |_device_id, _timeout| {
            Some((
                AdoptOutcome {
                    accepted: 2,
                    remaining: 0,
                },
                || {},
            ))
        },
        |_device_id, _status, _adopted, _remaining, _attempt| false,
    );

    assert_eq!(outcome, StopSettleOutcome::AckLost);
}

#[test]
fn settle_stop_pending_acks_before_writeback() {
    /* 刷盘（adopt_pending）可能超出驱动预算且不可取消，必须在 ack 之后
       才执行。这里记录两个动作的先后，防止有人把刷盘挪回 ack 前面。 */
    let acked = std::cell::Cell::new(false);
    let writeback_after_ack = std::cell::Cell::new(false);

    let outcome = super::settle_stop_pending_with(
        11,
        3,
        Duration::from_millis(200),
        |_device_id, _timeout| {
            Some((
                AdoptOutcome {
                    accepted: 5,
                    remaining: 5,
                },
                || writeback_after_ack.set(acked.get()),
            ))
        },
        |_device_id, _status, _adopted, _remaining, _attempt| {
            assert!(
                !writeback_after_ack.get(),
                "writeback must not run before ack"
            );
            acked.set(true);
            true
        },
    );

    assert!(acked.get());
    assert!(writeback_after_ack.get());
    assert_eq!(
        outcome,
        StopSettleOutcome::Adopted {
            accepted: 5,
            remaining: 5,
        }
    );
}

#[test]
fn settle_stop_pending_old_attempt_is_ack_lost() {
    /* 驱动只接受当前等待编号：用旧 attempt 回 ack 会被拒绝，宿主必须按
       ack 丢失处理，而不是把这次接管当作完成。 */
    const CURRENT_ATTEMPT: u32 = 7;
    let mut reported_attempt = None;
    let outcome = super::settle_stop_pending_with(
        10,
        CURRENT_ATTEMPT - 1,
        Duration::from_millis(200),
        |_device_id, _timeout| {
            Some((
                AdoptOutcome {
                    accepted: 4,
                    remaining: 0,
                },
                || {},
            ))
        },
        |_device_id, _status, _adopted, _remaining, attempt| {
            reported_attempt = Some(attempt);
            attempt == CURRENT_ATTEMPT
        },
    );

    assert_eq!(outcome, StopSettleOutcome::AckLost);
    assert_eq!(reported_attempt, Some(CURRENT_ATTEMPT - 1));
}
