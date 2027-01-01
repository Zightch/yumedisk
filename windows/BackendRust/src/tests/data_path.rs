use std::sync::Arc;
use std::thread;
use std::time::Duration;

use super::support::*;
use crate::appkernel::*;
use crate::disk::lock_state;
use crate::disk::staging::backlog_limit;
use crate::types::*;

#[test]
fn overlay_reads_follow_acceptance_order_and_event_write_order() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    media.set_data(512, b"BASE");
    let (disk, callbacks) = create_disk(&session, &fake, &media);

    assert_eq!(
        callbacks.stage_write(1, 0, 2, 512, b"AAAA"),
        AK_STATUS_SUCCESS
    );
    let (status, data) = callbacks.read_bytes(512, 4);
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert_eq!(data, b"AAAA");

    assert_eq!(
        callbacks.stage_write(1, 1, 2, 512, b"BBBB"),
        AK_STATUS_SUCCESS
    );
    let (_, data) = callbacks.read_bytes(512, 4);
    assert_eq!(data, b"BBBB");
    let (_, partial) = callbacks.read_bytes(510, 6);
    assert_eq!(partial, b"\0\0BBBB");

    callbacks.write_event_finished(1, AK_STATUS_SUCCESS);
    assert!(wait_until(
        || disk.snapshot().pending_write_fragments == 0,
        Duration::from_secs(2)
    ));
    let writes = media.write_calls();
    assert_eq!(
        writes,
        vec![(512, b"AAAA".to_vec()), (512, b"BBBB".to_vec())]
    );
    assert_eq!(media.data_snapshot(512, 4), b"BBBB");
    let (_, data) = callbacks.read_bytes(512, 4);
    assert_eq!(data, b"BBBB");
}

#[test]
fn write_event_finished_failure_discards_whole_event() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    assert_eq!(
        callbacks.stage_write(1, 0, 2, 512, b"aa"),
        AK_STATUS_SUCCESS
    );
    assert_eq!(
        callbacks.stage_write(1, 1, 2, 1024, b"bb"),
        AK_STATUS_SUCCESS
    );
    assert_eq!(
        callbacks.stage_write(2, 0, 1, 2048, b"cc"),
        AK_STATUS_SUCCESS
    );
    callbacks.write_event_finished(1, AK_STATUS_UNSUCCESSFUL);
    assert_eq!(disk.snapshot().pending_write_fragments, 1);
    assert_eq!(callbacks.read_bytes(512, 2).1, vec![0u8; 2]);
    assert_eq!(callbacks.read_bytes(1024, 2).1, vec![0u8; 2]);
    assert_eq!(callbacks.read_bytes(2048, 2).1, b"cc");
    assert_eq!(media.write_calls().len(), 0);
    assert!(lock_state(&disk.inner).commit_thread.is_none());
}

#[test]
fn commit_failure_restores_record_to_staging() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    media.set_write_read_fail(512);
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"retry-me"),
        AK_STATUS_SUCCESS
    );
    callbacks.write_event_finished(1, AK_STATUS_SUCCESS);
    assert!(wait_until(
        || {
            let state = lock_state(&disk.inner);
            state.staging.pending_fragments() == 1 && !state.staging.has_commit()
        },
        Duration::from_secs(2)
    ));
    assert_eq!(callbacks.read_bytes(512, 8).1, b"retry-me");
    assert_eq!(media.data_snapshot(512, 8), vec![0u8; 8]);
    media.clear_write_fail(512);
    assert!(disk.remove(RemovePolicy::Adopt).unwrap());
    assert_eq!(media.data_snapshot(512, 8), b"retry-me");
}

#[test]
fn read_bytes_waits_for_commit_and_leases_yield_both_ways() {
    let (fake, session) = open_default();
    let media = FakeMedia::with_caps(MEDIA_SIZE, true, true, None);
    media.set_data(512, b"OLD!");
    let (disk, callbacks) = create_disk(&session, &fake, &media);

    let (status, source, length) = callbacks.read_source(512, 4);
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert!(!source.is_null());
    assert_eq!(length, 4);
    let (status, _) = callbacks.write_target(1024, 4);
    assert_eq!(status, AK_STATUS_NOT_SUPPORTED);
    callbacks.release_read_sources(1);

    let (status, target) = callbacks.write_target(1024, 4);
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert!(!target.is_null());
    let (status, _, _) = callbacks.read_source(512, 4);
    assert_eq!(status, AK_STATUS_NOT_SUPPORTED);
    callbacks.release_write_targets(1);

    // Overlay overlap blocks both direct paths.
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"NEW!"),
        AK_STATUS_SUCCESS
    );
    assert_eq!(callbacks.read_source(512, 4).0, AK_STATUS_NOT_SUPPORTED);
    assert_eq!(callbacks.write_target(512, 4).0, AK_STATUS_NOT_SUPPORTED);
    assert_eq!(callbacks.read_source(4096, 4).0, AK_STATUS_SUCCESS);
    callbacks.release_read_sources(1);
    assert_eq!(callbacks.write_target(4096, 4).0, AK_STATUS_SUCCESS);
    callbacks.release_write_targets(1);

    // Commit waits for both leases and media copies; reads wait for commit.
    let gate = BlockGate::new();
    media.set_write_gate(Arc::clone(&gate));
    callbacks.write_event_finished(1, AK_STATUS_SUCCESS);
    gate.wait_entered();
    let read_callbacks = callbacks;
    let read_thread = thread::spawn(move || read_callbacks.read_bytes(512, 4));
    thread::sleep(Duration::from_millis(30));
    assert!(!read_thread.is_finished());
    gate.release();
    let (status, data) = read_thread.join().unwrap();
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert_eq!(data, b"NEW!");
    assert_eq!(media.data_snapshot(512, 4), b"NEW!");
    assert!(wait_until(
        || disk.snapshot().pending_write_fragments == 0,
        Duration::from_secs(2)
    ));
}

#[test]
fn commit_waits_for_read_lease_and_direct_write() {
    let (fake, session) = open_default();
    let media = FakeMedia::with_caps(MEDIA_SIZE, true, true, None);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"wait"),
        AK_STATUS_SUCCESS
    );

    let (status, source, _) = callbacks.read_source(1024, 4);
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert!(!source.is_null());
    callbacks.write_event_finished(1, AK_STATUS_SUCCESS);
    thread::sleep(Duration::from_millis(30));
    assert!(media.write_calls().is_empty());
    assert_eq!(disk.snapshot().pending_write_fragments, 1);
    callbacks.release_read_sources(1);
    assert!(wait_until(
        || !media.write_calls().is_empty(),
        Duration::from_secs(2)
    ));
    assert_eq!(media.data_snapshot(512, 4), b"wait");
    assert!(wait_until(
        || disk.snapshot().pending_write_fragments == 0,
        Duration::from_secs(2)
    ));

    // A direct write blocks the next commit until released.
    assert_eq!(
        callbacks.stage_write(2, 0, 1, 1024, b"next"),
        AK_STATUS_SUCCESS
    );
    let (status, target) = callbacks.write_target(2048, 4);
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert!(!target.is_null());
    let writes_before = media.write_calls().len();
    callbacks.write_event_finished(2, AK_STATUS_SUCCESS);
    thread::sleep(Duration::from_millis(30));
    assert_eq!(media.write_calls().len(), writes_before);
    callbacks.release_write_targets(1);
    assert!(wait_until(
        || media.write_calls().len() > writes_before,
        Duration::from_secs(2)
    ));
    assert_eq!(media.data_snapshot(1024, 4), b"next");
}

#[test]
fn stage_validation_and_slot_pool_behaviour() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);

    // data_length mismatch op.DataLength -> invalid, slot returned by AppKernel.
    let capacity = 16u32;
    let slot = callbacks.acquire_slot(capacity);
    let op = AkWriteOp {
        DiskRuntimeId: 0,
        EventId: 1,
        Seq: 0,
        TotalSeq: 1,
        Lba: 0,
        OffsetBytes: 0,
        ByteOffsetInWrite: 0,
        DataLength: 4,
        Flags: 0,
    };
    let (status, replacement) = callbacks.stage_write_raw(op, slot, capacity, slot, 3);
    assert_eq!(status, AK_STATUS_INVALID_PARAMETER);
    assert!(replacement.is_null());
    callbacks.release_slot(slot, capacity);

    // Data pointer outside the slot is invalid.
    let slot = callbacks.acquire_slot(capacity);
    let outside = [0u8; 4];
    let (status, _) = callbacks.stage_write_raw(op, slot, capacity, outside.as_ptr().cast(), 4);
    assert_eq!(status, AK_STATUS_INVALID_PARAMETER);
    callbacks.release_slot(slot, capacity);

    // Range beyond media or seq >= total_seq is invalid.
    assert_eq!(
        callbacks.stage_write(1, 0, 1, MEDIA_SIZE as u64 - 2, b"toolong"),
        AK_STATUS_INVALID_PARAMETER
    );
    assert_eq!(
        callbacks.stage_write(1, 1, 1, 0, b"badseq"),
        AK_STATUS_INVALID_PARAMETER
    );
    assert_eq!(disk.snapshot().pending_write_fragments, 0);

    // Pool matches capacity and caps cached blocks at 64.
    let first = callbacks.acquire_slot(128);
    callbacks.release_slot(first, 128);
    let reused = callbacks.acquire_slot(128);
    assert_eq!(first, reused);
    callbacks.release_slot(reused, 128);
    lock_state(&disk.inner).slot_pool.clear();

    let mut pointers = Vec::new();
    for _ in 0..70 {
        pointers.push(callbacks.acquire_slot(64));
    }
    for pointer in pointers {
        callbacks.release_slot(pointer, 64);
    }
    assert_eq!(lock_state(&disk.inner).slot_pool.len(), 64);
    assert!(
        lock_state(&disk.inner)
            .slot_pool
            .iter()
            .all(|slot| slot.len() == 64)
    );
}

#[test]
fn stage_write_rejects_duplicate_seq_and_mismatched_total_seq() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    assert_eq!(
        callbacks.stage_write(1, 0, 2, 512, b"first"),
        AK_STATUS_SUCCESS
    );
    assert_eq!(
        callbacks.stage_write(1, 0, 2, 1024, b"duplicate"),
        AK_STATUS_INVALID_PARAMETER
    );
    assert_eq!(
        callbacks.stage_write(1, 1, 3, 1024, b"wrong-total"),
        AK_STATUS_INVALID_PARAMETER
    );
    assert_eq!(disk.snapshot().pending_write_fragments, 1);

    assert_eq!(
        callbacks.stage_write(2, 0, 1, 1024, b"other-event"),
        AK_STATUS_SUCCESS
    );
    assert_eq!(
        callbacks.stage_write(1, 1, 2, 1536, b"second"),
        AK_STATUS_SUCCESS
    );
    assert_eq!(disk.snapshot().pending_write_fragments, 3);
}

#[test]
fn direct_write_and_read_copy_are_mutually_exclusive() {
    let (fake, session) = open_default();
    let media = FakeMedia::with_caps(MEDIA_SIZE, true, true, None);
    let (_disk, callbacks) = create_disk(&session, &fake, &media);

    // A held direct write prevents read_bytes from starting its media copy.
    let (status, target) = callbacks.write_target(512, 16);
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert!(!target.is_null());
    let gate = BlockGate::new();
    media.set_read_gate(Arc::clone(&gate));
    let read_callbacks = callbacks;
    let read_thread = thread::spawn(move || read_callbacks.read_bytes(512, 16));
    thread::sleep(Duration::from_millis(30));
    assert!(!gate.is_entered());
    callbacks.release_write_targets(1);
    gate.wait_entered();
    gate.release();
    assert_eq!(read_thread.join().unwrap().0, AK_STATUS_SUCCESS);

    // A held read copy rejects write_target while the copy lease is active.
    let gate = BlockGate::new();
    media.set_read_gate(Arc::clone(&gate));
    let read_callbacks = callbacks;
    let read_thread = thread::spawn(move || read_callbacks.read_bytes(1024, 16));
    gate.wait_entered();
    let (status, target) = callbacks.write_target(1024, 16);
    assert_eq!(status, AK_STATUS_NOT_SUPPORTED);
    assert!(target.is_null());
    gate.release();
    assert_eq!(read_thread.join().unwrap().0, AK_STATUS_SUCCESS);
    let (status, target) = callbacks.write_target(1024, 16);
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert!(!target.is_null());
    callbacks.release_write_targets(1);
}

#[test]
fn non_direct_commit_allows_disjoint_copy_but_orders_overlapping_copy() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (_disk, callbacks) = create_disk(&session, &fake, &media);
    let gate = BlockGate::new();
    media.set_write_gate(Arc::clone(&gate));
    media.set_data(516, b"next");
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"data"),
        AK_STATUS_SUCCESS
    );
    callbacks.write_event_finished(1, AK_STATUS_SUCCESS);
    gate.wait_entered();

    let overlap = thread::spawn(move || callbacks.read_bytes(515, 2));
    let adjacent = thread::spawn(move || callbacks.read_bytes(516, 4));
    let concurrent = wait_until(|| adjacent.is_finished(), Duration::from_secs(2));
    let blocked = !overlap.is_finished();
    gate.release();
    assert_eq!(
        adjacent.join().unwrap(),
        (AK_STATUS_SUCCESS, b"next".to_vec())
    );
    assert_eq!(overlap.join().unwrap(), (AK_STATUS_SUCCESS, b"an".to_vec()));
    assert!(concurrent && blocked);
}

#[test]
fn slow_read_copy_does_not_block_commit_for_non_direct_media() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let (disk, callbacks) = create_disk(&session, &fake, &media);
    let gate = BlockGate::new();
    media.set_read_gate(Arc::clone(&gate));
    let read_callbacks = callbacks;
    let read_thread = thread::spawn(move || read_callbacks.read_bytes(1024, 16));
    gate.wait_entered();

    assert_eq!(
        callbacks.stage_write(1, 0, 1, 512, b"fast"),
        AK_STATUS_SUCCESS
    );
    callbacks.write_event_finished(1, AK_STATUS_SUCCESS);
    assert!(wait_until(
        || {
            disk.snapshot().pending_write_fragments == 0 && media.data_snapshot(512, 4) == b"fast"
        },
        Duration::from_secs(2)
    ));
    assert!(lock_state(&disk.inner).commit_thread.is_some());

    gate.release();
    assert_eq!(read_thread.join().unwrap().0, AK_STATUS_SUCCESS);
}

#[test]
fn backpressure_waits_for_drain_or_stop() {
    assert_eq!(backlog_limit(1), 64);
    assert_eq!(backlog_limit(16), 64);
    assert_eq!(backlog_limit(96), 256);
    assert_eq!(backlog_limit(1000), 256);

    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let params = DiskParams {
        queue_depth: 1,
        write_slot_bytes: 4096,
        device_id: None,
        ..DiskParams::default()
    };
    let disk = create_fake_disk(&session, params, &media)
        .expect("disk");
    let callbacks = fake.record_for_handle(disk.snapshot().disk_handle);
    for index in 0..64u32 {
        assert_eq!(
            callbacks.stage_write(1, index, 64, u64::from(index) * 512, b"x"),
            AK_STATUS_SUCCESS
        );
    }
    assert_eq!(disk.snapshot().pending_write_fragments, 64);

    // Only independently committable work may hold up admission.
    let gate = BlockGate::new();
    media.set_write_gate(Arc::clone(&gate));
    callbacks.write_event_finished(1, AK_STATUS_SUCCESS);
    gate.wait_entered();
    let (tx, rx) = std::sync::mpsc::channel();
    let blocked = thread::spawn(move || {
        let status = callbacks.stage_write(2, 0, 1, 64 * 512, b"y");
        let _ = tx.send(status);
    });
    assert!(rx.recv_timeout(Duration::from_millis(50)).is_err());
    gate.release();
    assert_eq!(
        rx.recv_timeout(Duration::from_secs(2)).unwrap(),
        AK_STATUS_SUCCESS
    );
    blocked.join().unwrap();
    assert!(wait_until(
        || disk.snapshot().pending_write_fragments <= 1,
        Duration::from_secs(2)
    ));

    // StopRequest wakes a blocked stage_write with cancellation.
    let (fake2, session2) = open_default();
    let media2 = FakeMedia::new(MEDIA_SIZE);
    let params2 = DiskParams {
        queue_depth: 1,
        write_slot_bytes: 4096,
        ..DiskParams::default()
    };
    let disk2 = create_fake_disk(&session2, params2, &media2)
        .expect("disk2");
    let callbacks2 = fake2.record_for_handle(disk2.snapshot().disk_handle);
    for index in 0..64u32 {
        assert_eq!(
            callbacks2.stage_write(1, index, 64, u64::from(index) * 512, b"x"),
            AK_STATUS_SUCCESS
        );
    }
    let gate = BlockGate::new();
    media2.set_write_gate(Arc::clone(&gate));
    callbacks2.write_event_finished(1, AK_STATUS_SUCCESS);
    gate.wait_entered();
    let (tx, rx) = std::sync::mpsc::channel();
    let waiter = thread::spawn(move || {
        let status = callbacks2.stage_write(2, 0, 1, 64 * 512, b"y");
        let _ = tx.send(status);
    });
    assert!(rx.recv_timeout(Duration::from_millis(50)).is_err());
    assert_eq!(
        callbacks2.on_event(AkDiskEventType::StopRequest, 1, 0),
        AkEventResult::Handled
    );
    gate.release();
    assert_eq!(
        rx.recv_timeout(Duration::from_secs(2)).unwrap(),
        AK_STATUS_CANCELLED
    );
    waiter.join().unwrap();
}

#[test]
fn zero_length_read_source_and_write_target_are_not_supported() {
    let (fake, session) = open_default();
    let media = FakeMedia::with_caps(MEDIA_SIZE, true, true, None);
    let (_disk, callbacks) = create_disk(&session, &fake, &media);
    assert_eq!(callbacks.read_source(512, 0).0, AK_STATUS_NOT_SUPPORTED);
    assert_eq!(callbacks.write_target(512, 0).0, AK_STATUS_NOT_SUPPORTED);
    assert_eq!(callbacks.read_bytes(512, 0).0, AK_STATUS_SUCCESS);
}

#[test]
fn backpressure_pauses_leases_and_allows_overflow_until_direct_lease_returns() {
    let (fake, session) = open_default();
    let media = FakeMedia::with_caps(MEDIA_SIZE, true, true, None);
    let params = DiskParams {
        queue_depth: 1,
        write_slot_bytes: 4096,
        ..DiskParams::default()
    };
    let disk = create_fake_disk(&session, params, &media)
        .expect("disk");
    let callbacks = fake.record_for_handle(disk.snapshot().disk_handle);

    /* 63/64：尚未进入背压，可以拿直写租约。 */
    for index in 0..63u32 {
        assert_eq!(
            callbacks.stage_write(1, index, 64, u64::from(index) * 512, b"x"),
            AK_STATUS_SUCCESS
        );
    }
    let direct_offset = 60_000u64;
    let (status, target) = callbacks.write_target(direct_offset, 16);
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert!(!target.is_null());

    /* 第 64 片触及上限进入背压：新直写、读源租约都暂停。 */
    assert_eq!(
        callbacks.stage_write(1, 63, 64, 63 * 512, b"x"),
        AK_STATUS_SUCCESS
    );
    assert_eq!(disk.snapshot().pending_write_fragments, 64);
    assert_eq!(
        callbacks.write_target(direct_offset, 16).0,
        AK_STATUS_NOT_SUPPORTED
    );
    assert_eq!(callbacks.read_source(0, 16).0, AK_STATUS_NOT_SUPPORTED);

    /* 其他 worker 不能借用本 worker 的直写租约超限。提交者先等租约，再排到低水位。 */
    callbacks.write_event_finished(1, AK_STATUS_SUCCESS);

    /* AK 写线程在 Closed[] 前先发放同批剩余槽，持有租约的线程不能卡在这里。 */
    assert_eq!(
        callbacks.stage_write(2, 0, 1, 40_960, b"over"),
        AK_STATUS_SUCCESS
    );
    assert_eq!(disk.snapshot().pending_write_fragments, 65);
    let waiter_callbacks = callbacks;
    let (tx, rx) = std::sync::mpsc::channel();
    let waiter = thread::spawn(move || {
        let status = waiter_callbacks.stage_write(3, 0, 1, 45_056, b"wait");
        let _ = tx.send(status);
    });
    assert!(rx.recv_timeout(Duration::from_millis(50)).is_err());
    callbacks.release_write_targets(1);
    assert_eq!(
        rx.recv_timeout(Duration::from_secs(2)).unwrap(),
        AK_STATUS_SUCCESS
    );
    waiter.join().unwrap();
    assert!(wait_until(
        || disk.snapshot().pending_write_fragments == 2,
        Duration::from_secs(2)
    ));

    /* 背压解除后重新开放租约。 */
    let (status, source, _) = callbacks.read_source(0, 16);
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert!(!source.is_null());
    callbacks.release_read_sources(1);
    let (status, target) = callbacks.write_target(direct_offset, 16);
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert!(!target.is_null());
    callbacks.release_write_targets(1);
}

#[test]
fn full_batch_can_deliver_its_own_closed_and_finish_an_incomplete_event() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let disk = create_fake_disk(&session, DiskParams {
                queue_depth: 1,
                ..Default::default()
            }, &media)
        .unwrap();
    let cb = fake.record_for_handle(disk.snapshot().disk_handle);
    let (tx, rx) = std::sync::mpsc::channel();
    let worker = thread::spawn(move || {
        for seq in 0..65 {
            assert_eq!(
                cb.stage_write(1, seq, 65, 512 * u64::from(seq), b"a"),
                AK_STATUS_SUCCESS
            );
        }
        // AkWriteHandleCompletion processes fresh slots before applying Closed[].
        assert_eq!(cb.stage_write(2, 0, 1, 40960, b"b"), AK_STATUS_SUCCESS);
        cb.write_event_finished(1, AK_STATUS_SUCCESS);
        cb.write_event_finished(2, AK_STATUS_SUCCESS);
        tx.send(()).unwrap();
    });
    rx.recv_timeout(Duration::from_secs(2))
        .expect("worker blocked before Closed");
    worker.join().unwrap();
    assert!(wait_until(
        || disk.snapshot().pending_write_fragments == 0,
        Duration::from_secs(2)
    ));
    assert_eq!(media.data_snapshot(40960, 1), b"b");
}

#[test]
fn mixed_read_batch_can_finish_while_commit_drains_its_first_source() {
    let (fake, session) = open_default();
    let media = FakeMedia::with_caps(MEDIA_SIZE, true, true, None);
    let (disk, cb) = create_disk(&session, &fake, &media);
    assert_eq!(cb.read_source(512, 4).0, AK_STATUS_SUCCESS);
    assert_eq!(cb.stage_write(1, 0, 1, 1024, b"next"), AK_STATUS_SUCCESS);
    cb.write_event_finished(1, AK_STATUS_SUCCESS);
    assert!(wait_until(
        || {
            if cb.read_source(2048, 4).0 == AK_STATUS_NOT_SUPPORTED {
                return true;
            }
            cb.release_read_sources(1);
            false
        },
        Duration::from_secs(2)
    ));
    let (tx, rx) = std::sync::mpsc::channel();
    let reader = thread::spawn(move || tx.send(cb.read_bytes(1024, 4)).unwrap());
    let result = rx.recv_timeout(Duration::from_secs(2));
    assert!(media.write_calls().is_empty());
    cb.release_read_sources(1);
    assert_eq!(result.unwrap(), (AK_STATUS_SUCCESS, b"next".to_vec()));
    reader.join().unwrap();
    assert!(wait_until(
        || disk.snapshot().pending_write_fragments == 0,
        Duration::from_secs(2)
    ));
}

#[test]
fn byteio_slot_copy_counts_match_original_media_path() {
    let (fake, session) = open_default();
    let media = FakeMedia::with_caps(MEDIA_SIZE, true, true, None);
    let (_disk, callbacks) = create_disk(&session, &fake, &media);
    media.reset_io_counters();

    // Copy-path read: exactly one ByteIO read of the requested bytes.
    let (status, data) = callbacks.read_bytes(512, 4096);
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert_eq!(data.len(), 4096);
    assert_eq!(media.read_calls(), 1);
    assert_eq!(media.read_bytes_total(), 4096);

    // Direct read pointer: zero media copies.
    let (status, source, length) = callbacks.read_source(1024, 512);
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert!(!source.is_null());
    assert_eq!(length, 512);
    assert_eq!(media.read_calls(), 1);
    callbacks.release_read_sources(1);

    // Direct write target: zero media copies.
    let (status, target) = callbacks.write_target(2048, 512);
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert!(!target.is_null());
    assert!(media.write_calls().is_empty());
    callbacks.release_write_targets(1);

    // Commit copy path: one media write per staged fragment.
    let payload = vec![0x5Au8; 3000];
    assert_eq!(
        callbacks.stage_write(1, 0, 1, 4096, &payload),
        AK_STATUS_SUCCESS
    );
    callbacks.write_event_finished(1, AK_STATUS_SUCCESS);
    assert!(wait_until(
        || disk_fragments(&_disk) == 0,
        Duration::from_secs(2)
    ));
    let writes = media.write_calls();
    assert_eq!(writes.len(), 1);
    assert_eq!(writes[0].0, 4096);
    assert_eq!(writes[0].1, payload);
    assert_eq!(media.write_bytes_total(), 3000);

    // Staging overlay is applied after the single media read.
    assert_eq!(
        callbacks.stage_write(2, 0, 1, 4096, b"overlay"),
        AK_STATUS_SUCCESS
    );
    let reads_before = media.read_calls();
    let (status, data) = callbacks.read_bytes(4096, 7);
    assert_eq!(status, AK_STATUS_SUCCESS);
    assert_eq!(data, b"overlay");
    assert_eq!(media.read_calls(), reads_before + 1);
}

fn disk_fragments(disk: &Disk) -> u32 {
    disk.snapshot().pending_write_fragments
}
