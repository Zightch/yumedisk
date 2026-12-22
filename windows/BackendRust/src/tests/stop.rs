use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};

use super::support::*;
use crate::appkernel::*;
use crate::disk::lock_state;
use crate::types::*;

#[test]
fn stop_request_prepares_and_rejects_new_io() {
    let (fake, session) = open_default();
    let media = FakeMedia::with_caps(MEDIA_SIZE, true, true, None);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"staged"),
        AK_STATUS_SUCCESS
    );

    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopRequest, 7, 0),
        AkEventResult::Handled
    );
    let event = expect_event(&session);
    match event {
        Event::StopRequest { disk: d, attempt } => {
            assert_eq!(d.device_id(), disk.device_id());
            assert_eq!(attempt, 7);
        }
        other => panic!("unexpected event: {other:?}"),
    }

    assert_eq!(
        callbacks.stage_write(2, 0, 1, 1024, b"rejected"),
        AK_STATUS_CANCELLED
    );
    let (status, _target) = callbacks.write_target(4096, 512);
    assert_eq!(status, AK_STATUS_CANCELLED);
    assert!(media.write_calls().is_empty());
    assert_eq!(media.adopt_calls(), 0);
    assert_eq!(disk.snapshot().pending_write_fragments, 1);

    // A matching successful result adopts the staged record and returns to live.
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopResult, 7, 0),
        AkEventResult::Handled
    );
    assert!(wait_until(
        || media.adopt_calls() == 1 && disk.snapshot().pending_write_fragments == 0,
        Duration::from_secs(2)
    ));
    assert_eq!(media.adopt_calls(), 1);
    assert_eq!(media.adopted_writes(), vec![(512, b"staged".to_vec())]);
    assert_eq!(media.data_snapshot(512, 6), b"staged".to_vec());
    assert_eq!(disk.snapshot().pending_write_fragments, 0);
    match expect_event(&session) {
        Event::StopResult {
            disk: d,
            attempt,
            status,
        } => {
            assert_eq!(d.device_id(), disk.device_id());
            assert_eq!(attempt, 7);
            assert_eq!(status, 0);
        }
        other => panic!("unexpected event: {other:?}"),
    }
    assert_eq!(
        callbacks.stage_write(3, 0, 1, 2048, b"live-again"),
        AK_STATUS_SUCCESS
    );
}

#[test]
fn stop_result_nonzero_uses_normal_write_path_and_failure_restores_staging() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"rollback"),
        AK_STATUS_SUCCESS
    );
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopRequest, 3, 0),
        AkEventResult::Handled
    );
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopResult, 3, AK_STATUS_CANCELLED),
        AkEventResult::Handled
    );
    assert!(wait_until(
        || media.write_calls().len() == 1 && disk.snapshot().pending_write_fragments == 0,
        Duration::from_secs(2)
    ));
    assert_eq!(media.adopt_calls(), 0);
    assert_eq!(media.write_calls(), vec![(512, b"rollback".to_vec())]);
    assert_eq!(media.data_snapshot(512, 8), b"rollback");
    assert_eq!(disk.snapshot().pending_write_fragments, 0);
    expect_event(&session); // StopRequest
    expect_event(&session); // StopResult

    // Write failure returns the record to staging and the disk stays live.
    let fail_media = FakeMedia::new(MEDIA_SIZE);
    let (fail_disk, fail_callbacks) = create_disk(&session, &fake, &fail_media);
    assert_eq!(
        fail_callbacks.stage_write(5, 0, 1, 512, b"keep"),
        AK_STATUS_SUCCESS
    );
    fail_media.set_write_read_fail(512);
    assert_eq!(
        fail_callbacks.on_event(AkDiskEventType::StopRequest, 9, 0),
        AkEventResult::Handled
    );
    assert_eq!(
        fail_callbacks.on_event(AkDiskEventType::StopResult, 9, AK_STATUS_UNSUCCESSFUL),
        AkEventResult::Handled
    );
    assert_eq!(fail_disk.snapshot().pending_write_fragments, 1);
    // Stop result is delivered after the failed writeback completes.
    expect_event(&session); // StopRequest
    match expect_event(&session) {
        Event::StopResult {
            attempt, status, ..
        } => {
            assert_eq!(attempt, 9);
            assert_eq!(status, AK_STATUS_UNSUCCESSFUL);
        }
        other => panic!("unexpected event: {other:?}"),
    }
    assert_eq!(fail_disk.snapshot().pending_write_fragments, 1);
    // Live again: a new successful write event commits the restored record.
    fail_media.clear_write_fail(512);
    fail_callbacks.write_event_finished(5, AK_STATUS_SUCCESS);
    assert!(wait_until(
        || fail_disk.snapshot().pending_write_fragments == 0,
        Duration::from_secs(2)
    ));
    assert_eq!(fail_media.data_snapshot(512, 4), b"keep");
}

#[test]
fn stop_result_attempt_mismatch_and_new_attempt_replaces_preparation() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"one"),
        AK_STATUS_SUCCESS
    );
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopRequest, 10, 0),
        AkEventResult::Handled
    );
    // Wrong attempt is ignored: still prepared, nothing written.
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopResult, 9, 0),
        AkEventResult::Handled
    );
    assert_eq!(media.adopt_calls(), 0);
    assert_eq!(
        callbacks.stage_write(2, 0, 1, 1024, b"blocked"),
        AK_STATUS_CANCELLED
    );
    // New attempt during Prepared revokes the old preparation and prepares anew.
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopRequest, 11, 0),
        AkEventResult::Handled
    );
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopResult, 10, 0),
        AkEventResult::Handled
    );
    assert_eq!(media.adopt_calls(), 0);
    assert_eq!(media.write_calls().len(), 0);
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopResult, 11, 0),
        AkEventResult::Handled
    );
    assert!(wait_until(
        || media.adopt_calls() == 1 && disk.snapshot().pending_write_fragments == 0,
        Duration::from_secs(2)
    ));
    assert_eq!(media.adopt_calls(), 1);
    assert_eq!(disk.snapshot().pending_write_fragments, 0);
    let _ = expect_event(&session); // StopRequest 10
    let _ = expect_event(&session); // StopRequest 11
    match expect_event(&session) {
        Event::StopResult {
            attempt, status, ..
        } => {
            assert_eq!(attempt, 11);
            assert_eq!(status, 0);
        }
        other => panic!("unexpected event: {other:?}"),
    }
}

#[test]
fn stop_request_rejected_when_not_live_and_when_broken() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    assert_eq!(
        callbacks.on_event(AkDiskEventType::DeviceRemoved, 0, 0),
        AkEventResult::Handled
    );
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopRequest, 1, 0),
        AkEventResult::NotHandled
    );
    assert_eq!(session.disks().len(), 1);
    assert_eq!(disk.snapshot().lifecycle_text, "closed");
    /* 拒绝的准备不投递 StopRequest 事件；只剩前面的 DeviceRemoved。 */
    match expect_event(&session) {
        Event::DeviceRemoved { .. } => {}
        other => panic!("unexpected event: {other:?}"),
    }
    assert!(
        session
            .next_event(Some(Duration::from_millis(30)))
            .is_none()
    );

    // Broken session rejects preparation with Failed and keeps disk/handle.
    let (fake2, session2) = open_default();
    let media2 = FakeMedia::new(MEDIA_SIZE);
    let (_disk2, callbacks2) = create_disk(&session2, &fake2, &media2);
    fake2.push_notice(AkSessionNotice {
        Type: AkSessionNoticeType::Broken,
        Flags: 0,
        Status: AK_STATUS_UNSUCCESSFUL,
    });
    match expect_event(&session2) {
        Event::SessionBroken { status } => assert_eq!(status, AK_STATUS_UNSUCCESSFUL),
        other => panic!("unexpected event: {other:?}"),
    }
    assert_eq!(
        callbacks2.on_event(AkDiskEventType::StopRequest, 2, 0),
        AkEventResult::Failed
    );
    assert_eq!(session2.disks().len(), 1);
    assert!(
        session2
            .next_event(Some(Duration::from_millis(30)))
            .is_none()
    );
}

#[test]
fn device_removed_in_prepared_and_removing_states() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"pending"),
        AK_STATUS_SUCCESS
    );
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopRequest, 4, 0),
        AkEventResult::Handled
    );
    assert_eq!(
        callbacks.on_event(AkDiskEventType::DeviceRemoved, 0, 0),
        AkEventResult::Handled
    );
    // Preparation is invalidated; StopResult is ignored and records remain staged.
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopResult, 4, 0),
        AkEventResult::Handled
    );
    assert_eq!(media.adopt_calls(), 0);
    assert_eq!(disk.snapshot().pending_write_fragments, 1);
    assert!(disk.remove(RemovePolicy::Discard).unwrap().is_some());
    assert_eq!(media.discard_calls(), 1);
    assert!(fake.remove_calls().is_empty());

    // DeviceRemoved while removal is in progress completes normally.
    let gate = BlockGate::new();
    let gate_clone = Arc::clone(&gate);
    fake.set_remove_hook(Arc::new(move || gate_clone.enter()));
    let media2 = FakeMedia::new(MEDIA_SIZE);
    let (disk2, callbacks2) = create_disk(&session, &fake, &media2);
    let remove_disk = disk2.clone();
    let remove_thread = thread::spawn(move || remove_disk.remove(RemovePolicy::Discard));
    gate.wait_entered();
    assert_eq!(
        callbacks2.on_event(AkDiskEventType::DeviceRemoved, 0, 0),
        AkEventResult::Handled
    );
    gate.release();
    assert!(remove_thread.join().unwrap().unwrap().is_some());
    assert_eq!(fake.remove_calls().len(), 1);
}

#[test]
fn slow_stop_result_returns_immediately_and_does_not_block_other_disks() {
    let (fake, session) = open_default();
    let slow_media = FakeMedia::new(MEDIA_SIZE);
    let (slow_disk, slow_callbacks) = create_disk(&session, &fake, &slow_media);
    assert_eq!(
        slow_callbacks.stage_write(1, 0, 1, 512, b"slow"),
        AK_STATUS_SUCCESS
    );
    assert_eq!(
        slow_callbacks.on_event(AkDiskEventType::StopRequest, 42, 0),
        AkEventResult::Handled
    );
    match expect_event(&session) {
        Event::StopRequest { attempt, .. } => assert_eq!(attempt, 42),
        other => panic!("unexpected event: {other:?}"),
    }

    let gate = BlockGate::new();
    slow_media.set_adopt_gate(Arc::clone(&gate));
    let start = Instant::now();
    assert_eq!(
        slow_callbacks.on_event(AkDiskEventType::StopResult, 42, 0),
        AkEventResult::Handled
    );
    assert!(start.elapsed() < Duration::from_millis(500));
    gate.wait_entered();

    // While adopt is blocked the disk stays Prepared and no result event is sent.
    assert_eq!(
        slow_callbacks.stage_write(2, 0, 1, 1024, b"blocked"),
        AK_STATUS_CANCELLED
    );
    assert!(
        session
            .next_event(Some(Duration::from_millis(30)))
            .is_none()
    );

    // Another disk's top-level event handling continues on the same thread.
    let other_media = FakeMedia::new(MEDIA_SIZE);
    let (other_disk, other_callbacks) = create_disk(&session, &fake, &other_media);
    assert_eq!(
        other_callbacks.on_event(AkDiskEventType::StopRequest, 5, 0),
        AkEventResult::Handled
    );
    match expect_event(&session) {
        Event::StopRequest { disk, attempt } => {
            assert_eq!(disk.device_id(), other_disk.device_id());
            assert_eq!(attempt, 5);
        }
        other => panic!("unexpected event: {other:?}"),
    }
    assert_eq!(
        other_callbacks.on_event(AkDiskEventType::StopResult, 5, 0),
        AkEventResult::Handled
    );
    match expect_event(&session) {
        Event::StopResult {
            disk,
            attempt,
            status,
        } => {
            assert_eq!(disk.device_id(), other_disk.device_id());
            assert_eq!(attempt, 5);
            assert_eq!(status, 0);
        }
        other => panic!("unexpected event: {other:?}"),
    }
    // 无暂存记录的停止结果不创建提交线程、不调介质接管。
    assert_eq!(other_media.adopt_calls(), 0);

    // Releasing the slow adopt completes the writeback before the result event.
    gate.release();
    match expect_event(&session) {
        Event::StopResult {
            disk,
            attempt,
            status,
        } => {
            assert_eq!(disk.device_id(), slow_disk.device_id());
            assert_eq!(attempt, 42);
            assert_eq!(status, 0);
        }
        other => panic!("unexpected event: {other:?}"),
    }
    assert_eq!(slow_media.data_snapshot(512, 4), b"slow");
    assert_eq!(slow_disk.snapshot().pending_write_fragments, 0);
    assert_eq!(
        slow_callbacks.stage_write(3, 0, 1, 2048, b"live"),
        AK_STATUS_SUCCESS
    );
}

#[test]
fn stop_result_without_staged_records_skips_commit_thread() {
    let (fake, session) = open_default();
    let media = FakeMedia::with_caps(MEDIA_SIZE, false, false, Some(0x123));
    let disk = session
        .create_disk(small_params(), media_arc(&media))
        .expect("page disk");
    let callbacks = fake.record_for_handle(disk.snapshot().disk_handle);
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopRequest, 3, 0),
        AkEventResult::Handled
    );
    match expect_event(&session) {
        Event::StopRequest { attempt, .. } => assert_eq!(attempt, 3),
        other => panic!("unexpected event: {other:?}"),
    }
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopResult, 3, 0),
        AkEventResult::Handled
    );
    assert!(lock_state(&disk.inner).commit_thread.is_none());
    match expect_event(&session) {
        Event::StopResult {
            attempt, status, ..
        } => {
            assert_eq!(attempt, 3);
            assert_eq!(status, 0);
        }
        other => panic!("unexpected event: {other:?}"),
    }
    assert!(lock_state(&disk.inner).commit_thread.is_none());
    assert_eq!(media.adopt_calls(), 0);
    assert_eq!(disk.snapshot().lifecycle_text, "running");
}

#[test]
fn remove_discard_skips_commit_jobs_queued_before_removal() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    let gate = BlockGate::new();
    media.set_write_gate(Arc::clone(&gate));
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"first"),
        AK_STATUS_SUCCESS
    );
    assert_eq!(
        callbacks.stage_write(2, 0, 1, 1024, b"second"),
        AK_STATUS_SUCCESS
    );
    callbacks.write_event_finished(1, AK_STATUS_SUCCESS);
    gate.wait_entered();
    callbacks.write_event_finished(2, AK_STATUS_SUCCESS);
    let remove_disk = disk.clone();
    let remove_thread = thread::spawn(move || remove_disk.remove(RemovePolicy::Discard));
    thread::sleep(Duration::from_millis(30));
    assert!(!remove_thread.is_finished());
    gate.release();
    assert!(remove_thread.join().unwrap().unwrap().is_some());
    /* 正在写的那一片完成；排队的事件 2 不再提交，按 Discard 丢弃。 */
    assert_eq!(media.write_calls(), vec![(512, b"first".to_vec())]);
    assert_eq!(media.data_snapshot(1024, 6), vec![0u8; 6]);
    assert_eq!(media.adopt_calls(), 0);
    assert_eq!(media.discard_calls(), 1);
    assert_eq!(disk.snapshot().pending_write_fragments, 0);
}

#[test]
fn remove_discard_skips_stop_result_queued_before_removal() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    let gate = BlockGate::new();
    media.set_write_gate(Arc::clone(&gate));
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"committed"),
        AK_STATUS_SUCCESS
    );
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopRequest, 8, 0),
        AkEventResult::Handled
    );
    match expect_event(&session) {
        Event::StopRequest { attempt, .. } => assert_eq!(attempt, 8),
        other => panic!("unexpected event: {other:?}"),
    }
    callbacks.write_event_finished(1, AK_STATUS_SUCCESS);
    gate.wait_entered();
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopResult, 8, 0),
        AkEventResult::Handled
    );
    let remove_disk = disk.clone();
    let remove_thread = thread::spawn(move || remove_disk.remove(RemovePolicy::Discard));
    thread::sleep(Duration::from_millis(30));
    gate.release();
    assert!(remove_thread.join().unwrap().unwrap().is_some());
    /* 排队的 StopResult 不执行接管；记录交给 Discard，不产生 StopResult 事件。 */
    assert_eq!(media.write_calls(), vec![(512, b"committed".to_vec())]);
    assert_eq!(media.adopt_calls(), 0);
    assert_eq!(media.discard_calls(), 1);
    assert!(
        session
            .next_event(Some(Duration::from_millis(30)))
            .is_none()
    );
}
