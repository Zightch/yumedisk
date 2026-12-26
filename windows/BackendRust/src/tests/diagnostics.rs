use std::time::Duration;

use super::support::*;
use crate::appkernel::AkLifecycleState::Running;
use crate::appkernel::*;
use crate::error::NotifyError;

#[test]
fn diagnostics_snapshots_versions_and_wait_state() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    let handle = disk.snapshot().disk_handle;
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"diag"),
        AK_STATUS_SUCCESS
    );

    let snapshot = session.snapshot();
    assert!(snapshot.session_state_text.contains("lifecycle=running"));
    assert_eq!(snapshot.stats.heartbeat_sent, 11);
    assert_eq!(snapshot.stats.command_failures, 2);
    assert_eq!(snapshot.stats.protocol_failures, 3);
    assert_eq!(snapshot.stats.responses_queued, 4);
    assert_eq!(snapshot.stats.responses_dropped, 0);
    assert_eq!(snapshot.stats.session_notices_queued, 5);
    assert_eq!(snapshot.stats.session_notices_dropped, 1);
    assert_eq!(snapshot.stats.disk_count, 1);
    assert_eq!(snapshot.disks.len(), 1);
    let disk_snapshot = &snapshot.disks[0];
    assert_eq!(disk_snapshot.device_id, 1);
    assert_eq!(disk_snapshot.disk_handle, handle);
    assert_eq!(disk_snapshot.disk_size_bytes, MEDIA_SIZE as u64);
    assert_eq!(disk_snapshot.sector_size, 512);
    assert!(!disk_snapshot.read_only);
    assert!(!disk_snapshot.cache_busy);
    assert_eq!(disk_snapshot.pending_write_fragments, 1);
    assert_eq!(disk_snapshot.lifecycle_text, "running");
    assert!(disk_snapshot.online);

    let versions = session.component_version_snapshot();
    assert_eq!(versions.appkernel_version_text, "0.1.2.3");
    assert_eq!(versions.driver_version_text, "0.1.2.3");
    assert_eq!(versions.max_disk_count, 16);

    // Fallback to AkQueryComponentVersions when session state query fails.
    fake.set_session_state_error(Some(AK_STATUS_DEVICE_BUSY));
    let fallback = session.component_version_snapshot();
    assert_eq!(fallback.appkernel_version_text, "1.2.3.4");
    assert_eq!(fallback.driver_version_text, "5.6.7.8");
    assert_eq!(fallback.max_disk_count, 8);
    fake.set_session_state_error(None);

    let diagnostic = session.diagnostic_handle();
    let diag_snapshot = diagnostic.try_snapshot().expect("diagnostic snapshot");
    assert!(diag_snapshot.session_available);
    assert!(diag_snapshot.session_open);
    assert_eq!(diag_snapshot.session_id, 0x1234);
    assert!(diag_snapshot.heartbeat_running);
    assert!(diag_snapshot.transport_ready);
    assert_eq!(diag_snapshot.disk_count, 1);
    assert_eq!(diag_snapshot.disk_running_count, 1);
    assert_eq!(diag_snapshot.pending_write_fragments_total, 1);
    assert!(diag_snapshot.appkernel_stats_available);
    assert_eq!(diag_snapshot.heartbeat_sent, 11);
    assert_eq!(diag_snapshot.event_queue_capacity, 1024);

    // Response traffic is reflected only in diagnostics.
    fake.push_response(AkResponse {
        Type: AkResponseType::DiskOnline,
        DiskHandle: handle,
        ClientToken: 1,
        DiskRuntimeId: 1,
        EventId: 0,
        TotalSeq: 0,
        Flags: 0,
        Status: 0,
    });
    assert!(wait_until(
        || diagnostic
            .try_snapshot()
            .is_some_and(|snapshot| snapshot.responses_observed >= 1),
        Duration::from_secs(2)
    ));
    assert!(
        session
            .next_event(Some(Duration::from_millis(20)))
            .is_none()
    );

    // Worst wait state uses AkQueryDiskWaitState.
    fake.set_wait_state(
        handle,
        AkDiskWaitState {
            Stage: 2,
            DiskHandle: handle,
            ClientToken: 1,
            Generation: 4,
            StageStartTick: 100,
            StageElapsedMs: 1234,
            HostCallbacksActive: 2,
            WorkersTotal: 8,
            WorkersRemaining: 3,
        },
    );
    let wait = diagnostic.try_worst_disk_wait_state().expect("wait state");
    assert_eq!(wait.stage, 2);
    assert_eq!(wait.disk_handle, handle);
    assert_eq!(wait.client_token, 1);
    assert_eq!(wait.generation, 4);
    assert_eq!(wait.stage_elapsed_ms, 1234);
    assert_eq!(wait.host_callbacks_active, 2);
    assert_eq!(wait.workers_total, 8);
    assert_eq!(wait.workers_remaining, 3);

    fake.set_wait_state(
        handle,
        AkDiskWaitState {
            Stage: 0,
            DiskHandle: handle,
            ..AkDiskWaitState::default()
        },
    );
    assert!(diagnostic.try_worst_disk_wait_state().is_none());
}

#[test]
fn query_component_version_snapshot_without_session_uses_driver_query() {
    let snapshot = crate::query_component_version_snapshot();
    assert_eq!(
        snapshot.driver_version_text.is_empty(),
        snapshot.max_disk_count == 0
    );
}

#[test]
fn log_cache_keeps_last_256_lines_and_handle_dies_with_session() {
    let (fake, session) = open_default();
    for index in 0..260 {
        fake.emit_log(&format!("line-{index}"));
    }
    let lines = session.log_lines();
    assert_eq!(lines.len(), 256);
    assert_eq!(lines[0], "line-4");
    assert_eq!(lines[255], "line-259");
    let handle = session.diagnostic_handle();
    assert!(handle.try_snapshot().is_some());
    session.close();
    drop(session);
    assert!(handle.try_snapshot().is_none());
    assert!(handle.try_worst_disk_wait_state().is_none());
}

#[test]
fn notify_data_changed_maps_success_and_errors() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    let handle = disk.snapshot().disk_handle;
    disk.notify_data_changed().expect("notify ok");
    assert_eq!(fake.notify_calls(), vec![handle]);

    fake.set_disk_state(
        handle,
        AkDiskState {
            Lifecycle: AkLifecycleState::Removing as i32,
            DiskRuntimeId: u64::from(handle),
            LastError: 0,
        },
    );
    assert_eq!(disk.notify_data_changed(), Err(NotifyError::NotRunning));
    fake.set_disk_state(
        handle,
        AkDiskState {
            Lifecycle: Running as i32,
            DiskRuntimeId: u64::from(handle),
            LastError: 0,
        },
    );
    fake.set_notify_result(AK_STATUS_NOT_FOUND);
    assert_eq!(disk.notify_data_changed(), Err(NotifyError::DiskGone));
    fake.set_notify_result(0xC000_0022u32 as i32);
    assert_eq!(
        disk.notify_data_changed(),
        Err(NotifyError::AppKernel(0xC000_0022u32 as i32))
    );
    fake.set_notify_result(AK_STATUS_SUCCESS);
    fake.set_disk_query_error(handle, AK_STATUS_NOT_FOUND);
    assert_eq!(disk.notify_data_changed(), Err(NotifyError::DiskGone));
    fake.clear_disk_query_error(handle);
    assert!(disk.notify_data_changed().is_ok());
    assert_eq!(
        callbacks.on_event(AkDiskEventType::DeviceRemoved, 0, 0),
        AkEventResult::Handled
    );
    assert_eq!(disk.notify_data_changed(), Err(NotifyError::DiskGone));
    session.close();
    assert_eq!(disk.notify_data_changed(), Err(NotifyError::SessionClosing));
}
