use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};

use super::support::*;
use crate::appkernel::*;
use crate::types::*;

#[test]
fn event_queue_overflow_marks_session_broken() {
    let (fake, session) = open_fake(SessionConfig {
        initial_response_queue_capacity: 2,
        initial_session_notice_queue_capacity: 4,
    });
    let media = FakeMedia::new(MEDIA_SIZE);
    let (_disk, callbacks) = create_disk(&session, &fake, &media);
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopRequest, 1, 0),
        AkEventResult::Handled
    );
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopRequest, 2, 0),
        AkEventResult::Handled
    );
    assert_eq!(
        callbacks.on_event(AkDiskEventType::StopRequest, 3, 0),
        AkEventResult::Handled
    );
    match session.next_event(Some(Duration::from_secs(1))) {
        Some(Event::SessionBroken { status }) => {
            assert_eq!(status, crate::appkernel::AK_STATUS_INSUFFICIENT_RESOURCES);
        }
        other => panic!("expected broken event, got {other:?}"),
    }
    assert!(
        session
            .next_event(Some(Duration::from_millis(20)))
            .is_none()
    );
    assert_eq!(
        callbacks.stage_write(9, 0, 1, 0, b"rejected"),
        AK_STATUS_CANCELLED
    );
}

#[test]
fn session_broken_notice_enqueues_event_and_invalidates_session() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (_disk, callbacks) = create_disk(&session, &fake, &media);
    fake.push_notice(AkSessionNotice {
        Type: AkSessionNoticeType::Broken,
        Flags: 0,
        Status: AK_STATUS_UNSUCCESSFUL,
    });
    match session.next_event(Some(Duration::from_secs(2))) {
        Some(Event::SessionBroken { status }) => assert_eq!(status, AK_STATUS_UNSUCCESSFUL),
        other => panic!("expected broken event, got {other:?}"),
    }
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 0, b"rejected"),
        AK_STATUS_CANCELLED
    );
    assert_eq!(session.disks().len(), 1);
}

#[test]
fn next_event_timeout_wakeup_and_close_wakeup() {
    let (fake, session) = open_default();
    let start = Instant::now();
    assert!(
        session
            .next_event(Some(Duration::from_millis(30)))
            .is_none()
    );
    assert!(start.elapsed() >= Duration::from_millis(25));

    let session_arc = Arc::new(session);
    let media = FakeMedia::new(MEDIA_SIZE);
    let disk = session_arc
        .create_disk(small_params(), media_arc(&media))
        .expect("disk");
    let callbacks = fake.record_for_handle(disk.snapshot().disk_handle);
    let (tx, rx) = std::sync::mpsc::channel();
    let wait_session = Arc::clone(&session_arc);
    let waiter = thread::spawn(move || {
        let event = wait_session.next_event(Some(Duration::from_secs(5)));
        let _ = tx.send(event);
    });
    thread::sleep(Duration::from_millis(20));
    assert_eq!(
        callbacks.on_event(AkDiskEventType::DeviceRemoved, 0, 0),
        AkEventResult::Handled
    );
    match rx.recv_timeout(Duration::from_secs(2)).unwrap() {
        Some(Event::DeviceRemoved { disk: event_disk }) => {
            assert_eq!(event_disk.device_id(), disk.device_id());
        }
        other => panic!("unexpected event: {other:?}"),
    }
    waiter.join().unwrap();

    // Closing wakes a blocking next_event with None.
    let (tx, rx) = std::sync::mpsc::channel();
    let wait_session = Arc::clone(&session_arc);
    let waiter = thread::spawn(move || {
        let event = wait_session.next_event(None);
        let _ = tx.send(event.is_none());
    });
    thread::sleep(Duration::from_millis(20));
    let close_session = Arc::clone(&session_arc);
    let close_thread = thread::spawn(move || close_session.close());
    assert!(rx.recv_timeout(Duration::from_secs(2)).unwrap());
    close_thread.join().unwrap();
    waiter.join().unwrap();
}

#[test]
fn response_poll_error_marks_session_broken_and_stops_notification() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (_disk, _callbacks) = create_disk(&session, &fake, &media);
    fake.set_response_poll_error(Some(AK_STATUS_UNSUCCESSFUL));
    match session.next_event(Some(Duration::from_secs(2))) {
        Some(Event::SessionBroken { status }) => assert_eq!(status, AK_STATUS_UNSUCCESSFUL),
        other => panic!("expected broken event, got {other:?}"),
    }
    assert!(
        session
            .next_event(Some(Duration::from_millis(20)))
            .is_none()
    );
}
