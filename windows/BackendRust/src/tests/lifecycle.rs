use std::sync::Arc;
use std::sync::atomic::Ordering;
use std::thread;
use std::time::Duration;

use super::support::*;
use crate::appkernel::*;
use crate::DiskCallbacks;
use crate::disk::lock_state;
use crate::error::RemoveError;
use crate::types::*;

#[test]
fn remove_is_idempotent_and_returns_media_once() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, _callbacks) = create_disk(&session, &fake, &media);
    let handle = disk.snapshot().disk_handle;
    let clone = disk.clone();
    assert_eq!(clone.device_id(), disk.device_id());

    let first = disk.remove(RemovePolicy::Discard).expect("remove");
    assert!(first);
    assert_eq!(fake.remove_calls(), vec![handle]);
    let second = clone
        .remove(RemovePolicy::Discard)
        .expect("idempotent remove");
    assert!(!second);
    assert_eq!(fake.remove_calls(), vec![handle]);
    assert!(session.disks().is_empty());
    let snapshot = disk.snapshot();
    assert_eq!(snapshot.lifecycle_text, "closed");
    assert!(!snapshot.online);
    assert_eq!(snapshot.pending_write_fragments, 0);
    /* 拆除完成后句柄已 retire，快照不再暴露旧句柄。 */
    assert_eq!(snapshot.disk_handle, 0);
}

#[test]
fn remove_after_device_removed_skips_ak_remove() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    assert_eq!(
        callbacks.on_event(AkDiskEventType::DeviceRemoved, 0, 0),
        AkEventResult::Handled
    );
    let snapshot = disk.snapshot();
    assert_eq!(snapshot.lifecycle_text, "closed");
    assert!(!snapshot.online);
    match expect_event(&session) {
        Event::DeviceRemoved { disk: event_disk } => {
            assert_eq!(event_disk.device_id(), disk.device_id());
        }
        other => panic!("unexpected event: {other:?}"),
    }
    let removed = disk.remove(RemovePolicy::Discard).unwrap();
    assert!(removed);
    assert!(fake.remove_calls().is_empty());
}

#[test]
fn remove_treats_not_found_as_removed_and_reports_busy() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, _callbacks) = create_disk(&session, &fake, &media);
    let handle = disk.snapshot().disk_handle;
    fake.push_remove_result(AK_STATUS_DEVICE_BUSY);
    let error = expect_err(disk.remove(RemovePolicy::Discard), "busy");
    assert_eq!(error, RemoveError::RemoveFailed(AK_STATUS_DEVICE_BUSY));
    assert_eq!(session.disks().len(), 1);
    assert_eq!(disk.snapshot().lifecycle_text, "running");
    assert!(disk.snapshot().online);

    fake.push_remove_result(AK_STATUS_NOT_FOUND);
    let removed = disk.remove(RemovePolicy::Discard).expect("not found ok");
    assert!(removed);
    assert_eq!(fake.remove_calls(), vec![handle, handle]);
    assert!(!disk.remove(RemovePolicy::Discard).unwrap());
}

#[test]
fn remove_adopt_and_discard_handle_staged_records() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    assert_eq!(
        callbacks.stage_write(7, 0, 2, 512, b"first"),
        AK_STATUS_SUCCESS
    );
    assert_eq!(
        callbacks.stage_write(7, 1, 2, 1024, b"second"),
        AK_STATUS_SUCCESS
    );
    assert_eq!(disk.snapshot().pending_write_fragments, 2);
    let removed = disk.remove(RemovePolicy::Adopt).unwrap();
    assert!(removed);
    assert_eq!(media.adopt_calls(), 1);
    assert_eq!(media.discard_calls(), 0);
    assert_eq!(
        media.adopted_writes(),
        vec![(512u64, b"first".to_vec()), (1024u64, b"second".to_vec())]
    );
    assert_eq!(media.data_snapshot(512, 5), b"first");
    assert_eq!(media.data_snapshot(1024, 6), b"second");
    assert_eq!(disk.snapshot().pending_write_fragments, 0);

    let discard_media = FakeMedia::new(MEDIA_SIZE);
    let (discard_disk, discard_callbacks) = create_disk(&session, &fake, &discard_media);
    assert_eq!(
        discard_callbacks.stage_write(9, 0, 1, 512, b"discard-me"),
        AK_STATUS_SUCCESS
    );
    assert!(discard_disk.remove(RemovePolicy::Discard).unwrap());
    assert_eq!(discard_media.adopt_calls(), 0);
    assert_eq!(discard_media.discard_calls(), 1);
    assert_eq!(discard_media.data_snapshot(512, 10), vec![0u8; 10]);

    // Adopt failure keeps records staged and allows retry.
    let retry_media = FakeMedia::new(MEDIA_SIZE);
    let (retry_disk, retry_callbacks) = create_disk(&session, &fake, &retry_media);
    assert_eq!(
        retry_callbacks.stage_write(11, 0, 1, 512, b"retry"),
        AK_STATUS_SUCCESS
    );
    retry_media.fail_next_adopt();
    let error = expect_err(retry_disk.remove(RemovePolicy::Adopt), "adopt failure");
    assert_eq!(error, RemoveError::RemoveFailed(AK_STATUS_UNSUCCESSFUL));
    assert_eq!(retry_disk.snapshot().pending_write_fragments, 1);
    assert!(
        session
            .disks()
            .iter()
            .any(|d| d.device_id() == retry_disk.device_id())
    );
    assert!(retry_disk.remove(RemovePolicy::Adopt).unwrap());
    assert_eq!(retry_media.data_snapshot(512, 5), b"retry");
}

#[test]
fn close_is_idempotent_discards_disks_and_calls_ak_close_once() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (_disk, callbacks) = create_disk(&session, &fake, &media);
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"close-discard"),
        AK_STATUS_SUCCESS
    );
    // Unfinished stop preparation is cleaned up by close without writing media.
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopRequest, 6, 0),
        AkEventResult::Handled
    );
    let report = session.close();
    assert_eq!(report.disks_released, 1);
    assert_eq!(fake.close_calls(), 1);
    assert_eq!(fake.remove_calls().len(), 1);
    assert_eq!(media.discard_calls(), 1);
    assert_eq!(media.adopt_calls(), 0);
    assert!(media.write_calls().is_empty());
    assert!(session.disks().is_empty());
    let second = session.close();
    assert_eq!(second, report);
    assert_eq!(fake.close_calls(), 1);
}

#[test]
fn remove_waits_for_commit_thread_to_finish() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    let gate = BlockGate::new();
    media.set_write_gate(Arc::clone(&gate));
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"join"),
        AK_STATUS_SUCCESS
    );
    callbacks.write_event_finished(1, AK_STATUS_SUCCESS);
    assert!(lock_state(&disk.inner).commit_thread.is_some());
    gate.wait_entered();
    let remove_disk = disk.clone();
    let remove_thread = thread::spawn(move || remove_disk.remove(RemovePolicy::Discard));
    thread::sleep(Duration::from_millis(30));
    assert!(!remove_thread.is_finished());
    gate.release();
    assert!(remove_thread.join().unwrap().unwrap());
    assert_eq!(media.data_snapshot(512, 4), b"join");
    assert!(lock_state(&disk.inner).commit_thread.is_none());
}

#[test]
fn close_waits_for_in_flight_create() {
    let (fake, session) = open_default();
    let session = Arc::new(session);
    let gate = BlockGate::new();
    let gate_clone = Arc::clone(&gate);
    fake.set_create_hook(Arc::new(move || gate_clone.enter()));
    let media = FakeMedia::new(MEDIA_SIZE);
    let create_session = Arc::clone(&session);
    let create_thread =
        thread::spawn(move || create_fake_disk(&create_session, small_params(), &media));
    gate.wait_entered();
    let close_session = Arc::clone(&session);
    let close_thread = thread::spawn(move || close_session.close());
    thread::sleep(Duration::from_millis(30));
    assert!(!close_thread.is_finished());
    gate.release();
    let disk = create_thread
        .join()
        .unwrap()
        .expect("create completes before close");
    let report = close_thread.join().unwrap();
    assert_eq!(report.disks_released, 1);
    assert_eq!(fake.close_calls(), 1);
    assert!(session.disks().is_empty());
    assert_eq!(disk.snapshot().lifecycle_text, "closed");
    assert!(!disk.snapshot().online);
}

#[test]
fn drop_without_close_discards_without_calling_ak_close() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (_disk, callbacks) = create_disk(&session, &fake, &media);
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"drop"),
        AK_STATUS_SUCCESS
    );
    drop(session);
    assert_eq!(fake.close_calls(), 0);
    assert_eq!(media.discard_calls(), 1);
}

#[test]
fn commit_thread_is_lazy_and_joins_on_close() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    assert!(lock_state(&disk.inner).commit_thread.is_none());

    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"lazy"),
        AK_STATUS_SUCCESS
    );
    assert!(lock_state(&disk.inner).commit_thread.is_none());
    callbacks.write_event_finished(1, AK_STATUS_UNSUCCESSFUL);
    assert!(lock_state(&disk.inner).commit_thread.is_none());

    // Page-delivery and direct-write disks never create a commit thread.
    let page_media = FakeMedia::with_caps(MEDIA_SIZE, false, false, Some(0x99));
    let page_disk = create_fake_disk(&session, small_params(), &page_media)
        .expect("page disk");
    assert!(lock_state(&page_disk.inner).commit_thread.is_none());

    let direct_media = FakeMedia::with_caps(MEDIA_SIZE, false, true, None);
    let (direct_disk, direct_callbacks) = create_disk(&session, &fake, &direct_media);
    let (status, target) = direct_callbacks.write_target(512, 16);
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert!(!target.is_null());
    direct_callbacks.release_write_targets(1);
    direct_callbacks.write_event_finished(99, AK_STATUS_SUCCESS);
    assert!(lock_state(&direct_disk.inner).commit_thread.is_none());

    // First successful staged write creates the thread.
    let gate = BlockGate::new();
    media.set_write_gate(Arc::clone(&gate));
    assert_eq!(
        callbacks.stage_write(2, 0, 1, 512, b"slow"),
        AK_STATUS_SUCCESS
    );
    callbacks.write_event_finished(2, AK_STATUS_SUCCESS);
    assert!(lock_state(&disk.inner).commit_thread.is_some());
    gate.wait_entered();
    let session_arc = Arc::new(session);
    let close_thread = {
        let session_arc = Arc::clone(&session_arc);
        thread::spawn(move || session_arc.close())
    };
    thread::sleep(Duration::from_millis(30));
    assert!(!close_thread.is_finished());
    gate.release();
    let _ = close_thread.join().unwrap();
    assert!(lock_state(&disk.inner).commit_thread.is_none());
    assert_eq!(media.data_snapshot(512, 4), b"slow");
    assert_eq!(fake.close_calls(), 1);
}

#[test]
fn remove_waits_for_media_copy_and_direct_write() {
    let (fake, session) = open_default();
    let media = FakeMedia::with_caps(MEDIA_SIZE, true, true, None);
    let (disk, callbacks) = create_disk(&session, &fake, &media);

    // Held direct write blocks removal.
    let (status, target) = callbacks.write_target(512, 16);
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert!(!target.is_null());
    let remove_disk = disk.clone();
    let remove_thread = thread::spawn(move || remove_disk.remove(RemovePolicy::Discard));
    thread::sleep(Duration::from_millis(30));
    assert!(!remove_thread.is_finished());
    callbacks.release_write_targets(1);
    assert!(remove_thread.join().unwrap().unwrap());

    // Held media copy blocks removal.
    let media2 = FakeMedia::new(MEDIA_SIZE);
    let gate = BlockGate::new();
    media2.set_read_gate(Arc::clone(&gate));
    let (disk2, callbacks2) = create_disk(&session, &fake, &media2);
    let read_thread = thread::spawn(move || callbacks2.read_bytes(512, 16));
    gate.wait_entered();
    let remove_disk2 = disk2.clone();
    let remove_thread2 = thread::spawn(move || remove_disk2.remove(RemovePolicy::Discard));
    thread::sleep(Duration::from_millis(30));
    assert!(!remove_thread2.is_finished());
    gate.release();
    let (status, _) = read_thread.join().unwrap();
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert!(remove_thread2.join().unwrap().unwrap());
}

#[test]
fn session_drop_does_not_call_ak_close_and_media_drop_is_safe() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let disk = create_fake_disk(&session, small_params(), &media)
        .expect("disk");
    assert_eq!(disk.device_id(), 1);
    drop(session);
    assert_eq!(fake.close_calls(), 0);
    assert_eq!(disk.size_bytes(), MEDIA_SIZE as u64);
}

#[test]
fn session_drop_keeps_appkernel_referenced_objects_alive() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let media_weak = Arc::downgrade(&media);
    let drop_counter = media.drop_counter();
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"keep-alive"),
        AK_STATUS_SUCCESS
    );
    drop(disk);
    drop(session);

    // The session graph is intentionally leaked: AppKernel still owns session,
    // LogCtx and disk_ctx pointers until the process exits.
    assert_eq!(drop_counter.load(Ordering::SeqCst), 0);
    assert!(media_weak.upgrade().is_some());
    let (status, _) = callbacks.read_bytes(512, 4);
    assert_eq!(status, AK_STATUS_CANCELLED);
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopRequest, 1, 0),
        AkEventResult::NotHandled
    );
    fake.emit_log("log-after-session-drop");
    assert_eq!(fake.close_calls(), 0);
    assert!(fake.remove_calls().is_empty());
}

#[test]
fn events_arriving_during_create_are_not_lost() {
    let (fake, session) = open_default();
    fake.push_during_create_event(AkDiskEventType::DeviceRemoved, 0, 0);
    let media = FakeMedia::new(MEDIA_SIZE);
    let disk = create_fake_disk(&session, small_params(), &media)
        .expect("disk with create-window removal");
    assert_eq!(disk.snapshot().lifecycle_text, "closed");
    assert!(!disk.snapshot().online);
    match expect_event(&session) {
        Event::DeviceRemoved { disk: event_disk } => {
            assert_eq!(event_disk.device_id(), disk.device_id());
        }
        other => panic!("unexpected event: {other:?}"),
    }
    assert!(disk.remove(RemovePolicy::Discard).unwrap());
    assert!(fake.remove_calls().is_empty());

    // StopRequest delivered in the create window prepares the disk before the
    // create call returns and still delivers its event.
    let (fake2, session2) = open_default();
    fake2.push_during_create_event(AkDiskEventType::StopRequest, 5, 0);
    let media2 = FakeMedia::new(MEDIA_SIZE);
    let disk2 = create_fake_disk(&session2, small_params(), &media2)
        .expect("disk with create-window stop");
    let callbacks2 = fake2.record_for_handle(disk2.snapshot().disk_handle);
    assert_eq!(
        callbacks2.stage_write(1, 0, 1, 0, b"blocked"),
        AK_STATUS_CANCELLED
    );
    match expect_event(&session2) {
        Event::StopRequest { attempt, .. } => assert_eq!(attempt, 5),
        other => panic!("unexpected event: {other:?}"),
    }
    assert_eq!(
        callbacks2.on_event(AkDiskEventType::StopResult, 5, 0),
        AkEventResult::Handled
    );
    match expect_event(&session2) {
        Event::StopResult { attempt, .. } => assert_eq!(attempt, 5),
        other => panic!("unexpected event: {other:?}"),
    }
    assert_eq!(
        callbacks2.stage_write(2, 0, 1, 0, b"live"),
        AK_STATUS_SUCCESS
    );
}

#[test]
fn creating_disk_is_hidden_and_remove_rejects_until_created() {
    let (fake, session) = open_default();
    let session = Arc::new(session);
    let gate = BlockGate::new();
    let gate_clone = Arc::clone(&gate);
    fake.set_create_hook(Arc::new(move || gate_clone.enter()));
    let media = FakeMedia::new(MEDIA_SIZE);
    let create_session = Arc::clone(&session);
    let create_thread =
        thread::spawn(move || create_fake_disk(&create_session, small_params(), &media));
    gate.wait_entered();

    /* 建盘中的盘不出现在 disks()/snapshot()；直接拿内部对象删除要按创建中拒绝。 */
    assert!(session.disks().is_empty());
    assert!(session.snapshot().disks.is_empty());
    let creating = {
        let map = session
            .inner
            .disks
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        map.values()
            .next()
            .cloned()
            .expect("creating disk registered")
    };
    let error = expect_err(
        creating.teardown(RemovePolicy::Discard, false),
        "remove during create",
    );
    assert_eq!(error, RemoveError::DiskCreating);
    assert_eq!(
        lock_state(&creating).lifecycle,
        crate::disk::DiskLifecycle::Creating
    );
    assert!(fake.remove_calls().is_empty());

    gate.release();
    let disk = create_thread
        .join()
        .unwrap()
        .expect("create completes before close");
    assert_eq!(session.disks().len(), 1);
    assert_eq!(disk.snapshot().lifecycle_text, "running");
}

#[test]
fn close_panic_still_finishes_close_coordination() {
    let (fake, session) = open_default();
    let session = Arc::new(session);
    fake.set_close_hook(Arc::new(|| panic!("fake close panic")));
    let first_session = Arc::clone(&session);
    let first = thread::spawn(move || {
        std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| first_session.close()))
    });
    assert!(first.join().unwrap().is_err());

    /* 关闭者 panic 后，后续 close() 仍应返回。 */
    let second_session = Arc::clone(&session);
    let (tx, rx) = std::sync::mpsc::channel();
    let waiter = thread::spawn(move || {
        let report = second_session.close();
        let _ = tx.send(report);
    });
    let report = rx
        .recv_timeout(Duration::from_secs(2))
        .expect("second close returns");
    assert_eq!(report, CloseReport::default());
    waiter.join().unwrap();
}

#[test]
fn failed_remove_preserves_write_closed_during_ak_call() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, cb) = create_disk(&session, &fake, &media);
    let gate = BlockGate::new();
    let during_remove = Arc::clone(&gate);
    fake.set_remove_hook(Arc::new(move || during_remove.enter()));
    fake.push_remove_result(AK_STATUS_DEVICE_BUSY);
    assert_eq!(cb.stage_write(1, 0, 1, 512, b"saved"), AK_STATUS_SUCCESS);
    let removing = disk.clone();
    let worker = thread::spawn(move || removing.remove(RemovePolicy::Discard));
    gate.wait_entered();
    cb.write_event_finished(1, AK_STATUS_SUCCESS);
    assert!(media.write_calls().is_empty());
    gate.release();
    assert_eq!(
        expect_err(worker.join().unwrap(), "busy"),
        RemoveError::RemoveFailed(AK_STATUS_DEVICE_BUSY)
    );
    assert!(wait_until(
        || disk.snapshot().pending_write_fragments == 0,
        Duration::from_secs(2)
    ));
    assert_eq!(media.data_snapshot(512, 5), b"saved");
    assert!(disk.remove(RemovePolicy::Discard).unwrap());
}

#[test]
fn simultaneous_closers_share_report_and_retire_once() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (_disk, _) = create_disk(&session, &fake, &media);
    let session = Arc::new(session);
    let start = Arc::new(std::sync::Barrier::new(8));
    let threads: Vec<_> = (0..8)
        .map(|_| {
            let s = Arc::clone(&session);
            let start = Arc::clone(&start);
            thread::spawn(move || {
                start.wait();
                s.close()
            })
        })
        .collect();
    for t in threads {
        assert_eq!(t.join().unwrap().disks_released, 1);
    }
    assert_eq!(fake.close_calls(), 1);
    assert_eq!(media.discard_calls(), 1);
    let snapshot = session.diagnostic_handle().try_snapshot().unwrap();
    assert_eq!(snapshot.session_state_text, "lifecycle=closed");
    assert!(!snapshot.transport_ready);
}

#[test]
fn page_access_requires_valid_section_and_flush_failure_is_observable() {
    let (fake, session) = open_default();
    let zero_section = FakeMedia::with_caps(MEDIA_SIZE, false, false, Some(0));
    // Explicit Page with a zero handle must be rejected; missing capacity is rejected too.
    let error2 = session
        .create_disk(
            small_params(),
            crate::DiskAccess::Page(crate::Section {
                handle: 0,
                size_bytes: MEDIA_SIZE as u64,
            }),
            fake_callbacks(&zero_section),
        )
        .unwrap_err();
    assert_eq!(error2.kind, crate::CreateDiskErrorKind::InvalidConfig);
    let zero_size = session
        .create_disk(
            small_params(),
            crate::DiskAccess::Page(crate::Section {
                handle: 0x77,
                size_bytes: 0,
            }),
            fake_callbacks(&zero_section),
        )
        .unwrap_err();
    assert_eq!(zero_size.kind, crate::CreateDiskErrorKind::MediaSizeMismatch);

    // Page StopResult reports mapping flush failure as unsuccessful.
    let page_media = FakeMedia::with_caps(MEDIA_SIZE, false, false, Some(0x55));
    let (page_disk, callbacks) = create_disk(&session, &fake, &page_media);
    page_media.fail_flush_page(true);
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopRequest, 1, 0),
        AkEventResult::Handled
    );
    let _ = expect_event(&session);
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopResult, 1, 0),
        AkEventResult::Handled
    );
    match expect_event(&session) {
        Event::StopResult { status, .. } => assert_eq!(status, AK_STATUS_UNSUCCESSFUL),
        other => panic!("unexpected event: {other:?}"),
    }
    assert!(page_media.flush_page_calls() >= 1);
    assert_eq!(page_disk.snapshot().lifecycle_text, "running");

    // Remove Adopt also fails while page flush fails, retains responsibility, then succeeds.
    let error = page_disk.remove(RemovePolicy::Adopt).unwrap_err();
    assert_eq!(error, RemoveError::RemoveFailed(AK_STATUS_UNSUCCESSFUL));
    assert!(session.disks().iter().any(|d| d.device_id() == page_disk.device_id()));
    page_media.fail_flush_page(false);
    assert!(page_disk.remove(RemovePolicy::Adopt).unwrap());
    assert!(session.disks().is_empty());
}

#[test]
fn disk_destroy_leaves_app_owned_media_until_pending_adopt_finishes() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let drop_counter = media.drop_counter();
    media.set_adopted_count(1);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"pending"),
        AK_STATUS_SUCCESS
    );
    assert!(disk.remove(RemovePolicy::Adopt).unwrap());
    assert_eq!(media.adopted_writes(), vec![(512, b"pending".to_vec())]);
    assert_eq!(media.adopted_count(), 1);
    drop(disk);
    // Disk is gone but the application still owns media while adopted_count != 0.
    assert!(session.disks().is_empty());
    assert_eq!(drop_counter.load(Ordering::SeqCst), 0);
    assert!(media.adopted_count() != 0);
    media.discard_pending();
    media.set_adopted_count(0);
    drop(media);
    assert_eq!(drop_counter.load(Ordering::SeqCst), 1);
}
