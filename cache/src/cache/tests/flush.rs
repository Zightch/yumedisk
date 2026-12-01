use super::*;

#[test]
fn overlapping_submission_blocks_until_inflight_ack() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let mut config = test_config(8);
    config.large_write_bypass_bytes = 8;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    cache.write_locked(0, &[1u8; 8]).unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(1)));

    let done = Arc::new(AtomicBool::new(false));
    let worker_cache = Arc::clone(&cache);
    let worker_done = Arc::clone(&done);
    let worker = thread::spawn(move || {
        worker_cache.write_locked(4, &[2u8; 8]).unwrap();
        worker_done.store(true, Ordering::Release);
    });

    thread::sleep(Duration::from_millis(100));
    assert!(
        !done.load(Ordering::Acquire),
        "overlapping submit must wait for the inflight range"
    );

    gate.open(HookPoint::BeforeRightWrite);
    gate.release_all_current(HookPoint::BeforeRightWrite);
    worker.join().unwrap();
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    let storage = right.storage_slice(0, 16);
    assert_eq!(&storage[..4], &[1, 1, 1, 1]);
    assert_eq!(&storage[4..12], &[2u8; 8]);
    assert_eq!(&storage[12..], &[12, 13, 14, 15]);
}

#[test]
fn non_overlapping_submission_is_accepted_while_a_batch_is_inflight() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let mut config = test_config(8);
    config.large_write_bypass_bytes = 8;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache =
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap();

    cache.write_locked(0, &[1u8; 8]).unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(1)));
    cache.write_locked(32, &[3u8; 8]).unwrap();

    gate.open(HookPoint::BeforeRightWrite);
    gate.release_all_current(HookPoint::BeforeRightWrite);
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    assert_eq!(right.storage_slice(0, 8), vec![1u8; 8]);
    assert_eq!(right.storage_slice(32, 8), vec![3u8; 8]);
}

#[test]
fn failed_flush_range_is_requeued_and_retried() {
    let failures = IoFailureController::new();
    failures.fail_once(IoOperation::Write, Some(0), CacheError::NotImplemented);
    let right = MemoryAtIo::with_failures(
        8,
        test_bytes(64),
        crate::test_support::IoTimings::default(),
        failures,
    );
    let cache = Cache::new(test_config(8), right.clone()).unwrap();

    cache.write_locked(0, &[7u8; 8]).unwrap();
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    assert_eq!(right.storage_slice(0, 8), vec![7u8; 8]);
    let writes = right
        .take_log()
        .into_iter()
        .filter(|entry| entry.operation == IoOperation::Write)
        .collect::<Vec<_>>();
    assert_eq!(writes.len(), 2);
    assert!(writes[0].result.is_err());
    assert!(writes[1].result.is_ok());
}

#[test]
fn flush_and_wait_flushes_resident_and_pending_data() {
    let (cache, right) = cache_with(8, 64);
    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    cache.write_locked(1, &[10, 11]).unwrap();
    cache.write_locked(8, &[20, 21, 22]).unwrap();

    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    let storage = right.storage_slice(0, 16);
    assert_eq!(&storage[..4], &[0, 10, 11, 3]);
    assert_eq!(&storage[8..11], &[20, 21, 22]);
    assert_eq!(cache.activity_snapshot().dirty_block_count, 0);
}

#[test]
fn adjacent_partial_writes_merge_inside_the_merge_window() {
    let mut config = test_config(8);
    config.dirty_scan_interval = Duration::from_millis(100);
    config.flush_merge_ttl = Duration::from_millis(300);
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_locked(0, &[1, 2]).unwrap();
    cache.write_locked(2, &[3, 4]).unwrap();

    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    assert_eq!(write_calls(&right.take_log()), vec![(0, 4)]);
}

#[test]
fn non_adjacent_partial_writes_stay_separate() {
    let mut config = test_config(8);
    config.dirty_scan_interval = Duration::from_millis(100);
    config.flush_merge_ttl = Duration::from_millis(300);
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_locked(0, &[1]).unwrap();
    cache.write_locked(4, &[2]).unwrap();

    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    let mut calls = write_calls(&right.take_log());
    calls.sort_unstable();
    assert_eq!(calls, vec![(0, 1), (4, 1)]);
}

#[test]
fn multi_block_partial_write_coalesces_into_one_range() {
    let mut config = test_config(8);
    config.dirty_scan_interval = Duration::from_millis(100);
    config.flush_merge_ttl = Duration::from_millis(300);
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();

    // 2..14 跨块 0 和块 1，两块都不是整块写。
    cache.write_locked(2, &[9u8; 12]).unwrap();

    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    assert_eq!(write_calls(&right.take_log()), vec![(2, 12)]);
    assert_eq!(&right.storage_slice(2, 12), &[9u8; 12]);
}

#[test]
fn full_block_write_does_not_wait_for_the_merge_window() {
    let mut config = test_config(8);
    config.dirty_scan_interval = Duration::from_millis(100);
    config.flush_merge_ttl = Duration::from_secs(30);
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_locked(0, &[5u8; 8]).unwrap();

    wait_until(Duration::from_secs(1), || {
        write_calls(&right.log_snapshot()).contains(&(0, 8))
    });
    assert!(read_calls(&right.log_snapshot()).is_empty());
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();
    assert_eq!(right.storage_slice(0, 8), vec![5u8; 8]);
}

#[test]
fn flush_batch_spans_multiple_blocks_and_coalesces_at_the_flush_layer() {
    let mut config = test_config(4096);
    config.large_write_bypass_bytes = 64 * 1024;
    let right = MemoryAtIo::from_bytes(4096, test_bytes(256 * 1024));
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_locked(0, &[1u8; 64 * 1024]).unwrap();
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    assert_eq!(write_calls(&right.take_log()), vec![(0, 64 * 1024)]);
    assert!(right.storage_slice(0, 16) == vec![1u8; 16]);
}
