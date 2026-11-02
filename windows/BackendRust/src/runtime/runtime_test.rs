use std::sync::Arc;
use std::sync::Mutex;
use std::sync::RwLock;

use super::BackendContext;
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
    target_id: u32,
    handle: usize,
) -> Arc<RwLock<DiskRuntime>> {
    let disk_config = DiskConfig {
        target_id,
        disk_size_bytes: 4096,
        ..DiskConfig::default()
    };
    let runtime = Arc::new(RwLock::new(DiskRuntime::new(
        Arc::clone(&context.inner),
        &disk_config,
    )));
    runtime
        .write()
        .expect("disk runtime poisoned")
        .lifecycle
        .handle = handle;
    context.insert_disk_runtime(Arc::clone(&runtime));
    runtime
}

#[test]
fn find_first_free_target_defaults_to_zero() {
    let context = BackendContext::new();
    assert_eq!(context.find_first_free_target(), 0);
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
fn diagnostic_handle_does_not_keep_backend_alive() {
    let handle = {
        let context = BackendContext::new();
        context.diagnostic_handle()
    };

    assert_eq!(handle.try_snapshot(), Default::default());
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
fn snapshot_managed_disks_reports_media_cache_busy() {
    let context = BackendContext::new();
    let runtime = insert_test_runtime(&context, 7, 0);
    runtime
        .write()
        .expect("disk runtime poisoned")
        .media
        .instance = Some(Box::new(DummyMedia {
        size_bytes: 4096,
        cache_busy: true,
    }));

    let snapshots = context.snapshot_managed_disks();
    assert_eq!(snapshots.len(), 1);
    assert!(snapshots[0].cache_busy);
}

#[test]
fn snapshot_managed_disks_reports_staged_writes_and_last_activity() {
    let context = BackendContext::new();
    let runtime = insert_test_runtime(&context, 7, 0);
    {
        let guard = runtime.read().expect("disk runtime poisoned");
        *guard
            .backlog
            .pending
            .lock()
            .expect("staging backlog poisoned") = 3;
        guard
            .last_write_activity_ms
            .store(1_700_000_000_000, std::sync::atomic::Ordering::Relaxed);
    }

    let snapshots = context.snapshot_managed_disks();
    assert_eq!(snapshots.len(), 1);
    assert_eq!(snapshots[0].pending_write_fragments, 3);
    assert_eq!(snapshots[0].last_write_activity_ms, 1_700_000_000_000);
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
fn notify_data_changed_rejects_unknown_target() {
    let context = BackendContext::new();
    let _guard = open_fake_session(&context);
    let mut error = String::new();
    let ok = context.notify_managed_disk_data_changed(3, Some(&mut error));
    assert!(!ok);
    assert_eq!(error, "target-not-found");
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
            target_id: 23,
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
    context.enqueue_disk_response(&appkernel::AkResponse {
        response_type: appkernel::AkResponseType::WriteFinalCommitted,
        target_id: 3,
        disk_runtime_id: 44,
        event_id: 55,
        total_seq: 2,
        flags: 1,
        status: appkernel::AK_STATUS_SUCCESS,
    });
    context.enqueue_disk_response(&appkernel::AkResponse {
        response_type: appkernel::AkResponseType::WriteFinalRejected,
        target_id: 4,
        disk_runtime_id: 45,
        event_id: 56,
        total_seq: 3,
        flags: 2,
        status: appkernel::AK_STATUS_UNSUCCESSFUL,
    });

    let first = context
        .poll_managed_disk_response()
        .expect("first response should exist");
    assert_eq!(
        first.response_type,
        ManagedDiskResponseType::WriteFinalCommitted
    );
    assert_eq!(first.target_id, 3);
    assert_eq!(first.event_id, 55);

    let second = context
        .poll_managed_disk_response()
        .expect("second response should exist");
    assert_eq!(
        second.response_type,
        ManagedDiskResponseType::WriteFinalRejected
    );
    assert_eq!(second.target_id, 4);
    assert_eq!(second.event_id, 56);

    assert!(context.poll_managed_disk_response().is_none());
}

#[test]
fn poll_managed_disk_event_returns_fifo_order() {
    let context = BackendContext::new();
    context.enqueue_disk_event(&appkernel::AkDiskEvent {
        event_type: appkernel::AkDiskEventType::Reserved0,
        target_id: 9,
        disk_runtime_id: 101,
        flags: 1,
        status: appkernel::AK_STATUS_SUCCESS,
    });

    let event = context
        .poll_managed_disk_event()
        .expect("event should exist");
    assert_eq!(event.event_type, ManagedDiskEventType::Reserved0);
    assert_eq!(event.target_id, 9);
    assert_eq!(event.disk_runtime_id, 101);
    assert_eq!(event.flags, 1);
    assert_eq!(event.status, appkernel::AK_STATUS_SUCCESS);
    assert!(context.poll_managed_disk_event().is_none());
}
