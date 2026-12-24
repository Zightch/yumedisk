use super::*;
use crate::test_support::scheduler_probe::SchedulerProbe;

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

    cache.write_at(0, &[1u8; 8]).unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(1)));

    let done = Arc::new(AtomicBool::new(false));
    let worker_cache = Arc::clone(&cache);
    let worker_done = Arc::clone(&done);
    let worker = thread::spawn(move || {
        worker_cache.write_at(4, &[2u8; 8]).unwrap();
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

    cache.write_at(0, &[1u8; 8]).unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(1)));
    cache.write_at(32, &[3u8; 8]).unwrap();

    gate.open(HookPoint::BeforeRightWrite);
    gate.release_all_current(HookPoint::BeforeRightWrite);
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    assert_eq!(right.storage_slice(0, 8), vec![1u8; 8]);
    assert_eq!(right.storage_slice(32, 8), vec![3u8; 8]);
}

#[test]
fn failed_flush_range_is_requeued_and_retried() {
    let failures = IoFailureController::new();
    failures.fail_once(
        IoOperation::Write,
        Some(0),
        AtIoError::Unavailable("injected failure".into()),
    );
    let right = MemoryAtIo::with_failures(
        8,
        test_bytes(64),
        crate::test_support::IoTimings::default(),
        failures,
    );
    let cache = Cache::new(test_config(8), right.clone()).unwrap();

    cache.write_at(0, &[7u8; 8]).unwrap();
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
fn background_scan_respects_the_pending_limit_and_dispatches_under_pressure() {
    let mut config = test_config(8);
    config.fifo_capacity_blocks = 8;
    config.lru_capacity_blocks = 8;
    config.dirty_scan_interval = Duration::from_millis(100);
    // TTL 远大于测试时长：只有容量压力路径会提前派发。
    config.flush_merge_ttl = Duration::from_secs(30);
    config.flush_pending_limit_bytes = 16;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();

    // 把 8 个块读成 Ready，再各写 4 字节，共 32 字节脏数据 > 上限。
    for block in 0..8u64 {
        cache.read_at(block * 8, &mut [0u8; 1]).unwrap();
    }
    for block in 0..8u64 {
        cache.write_at(block * 8, &[0x5A; 4]).unwrap();
    }
    assert!(write_calls(&right.take_log()).is_empty());

    let deadline = std::time::Instant::now() + Duration::from_secs(3);
    let mut dispatched = false;
    while std::time::Instant::now() < deadline {
        let snapshot = cache.debug_snapshot();
        let pending_bytes = snapshot
            .flush_ranges
            .iter()
            .filter(|range| !range.inflight)
            .map(|range| range.len)
            .sum::<usize>();
        assert!(
            pending_bytes <= 16,
            "background scan moved more than the pending limit: {pending_bytes}"
        );
        if !write_calls(&right.log_snapshot()).is_empty() {
            dispatched = true;
            break;
        }
        thread::sleep(Duration::from_millis(5));
    }
    assert!(
        dispatched,
        "scheduler did not dispatch under producer capacity pressure before the TTL"
    );

    cache.flush_and_wait(Duration::from_secs(2)).unwrap();
    for block in 0..8usize {
        assert_eq!(right.storage_slice(block * 8, 4), vec![0x5A; 4]);
    }
}

#[test]
fn forced_flush_with_persistent_write_failures_times_out_without_spinning() {
    let failures = IoFailureController::new();
    failures.fail_persistently(
        IoOperation::Write,
        None,
        AtIoError::Unavailable("injected failure".into()),
    );
    let mut config = test_config(8);
    config.large_write_bypass_bytes = 8;
    config.flush_merge_ttl = Duration::from_secs(30);
    let right = MemoryAtIo::with_failures(
        8,
        test_bytes(64),
        crate::test_support::IoTimings::default(),
        failures.clone(),
    );
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_at(0, &[7u8; 8]).unwrap();
    let started = std::time::Instant::now();
    let error = cache
        .flush_and_wait(Duration::from_millis(300))
        .unwrap_err();
    assert!(
        matches!(error, CacheError::TimedOut { .. }),
        "a persistently failing backend must report a timeout, got {error:?}"
    );
    assert!(
        started.elapsed() < Duration::from_secs(3),
        "flush_and_wait held the cache lock too long"
    );

    // 退避期间重试次数有界；没有退避时这里会是成千上万次。
    let attempts = write_calls(&right.take_log()).len();
    assert!(attempts >= 2, "expected at least one retry, got {attempts}");
    assert!(
        attempts <= 10,
        "write retries were not backed off: {attempts} attempts in 300ms"
    );

    failures.clear_all();
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();
    assert_eq!(right.storage_slice(0, 8), vec![7u8; 8]);
}

#[test]
fn forced_flush_wait_does_not_spin_while_a_right_write_is_blocked() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let mut config = test_config(8);
    // large write 旁路让这次写直接进 flush，由 send worker 写远端。
    config.large_write_bypass_bytes = 8;
    config.dirty_scan_interval = Duration::from_millis(100);
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );
    let probe = SchedulerProbe::register(&cache.runtime.producer_changed);

    cache.write_at(0, &[7u8; 8]).unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(1)));

    let waiter_cache = Arc::clone(&cache);
    let waiter = thread::spawn(move || waiter_cache.flush_and_wait(Duration::from_secs(3)));

    // 让 flush_and_wait 进入等待，然后在一个“远端写仍然阻塞、没有任何进展”的
    // 窗口里统计调度器扫描和唤醒次数。修复前等待者每次醒来都会重新通知调度器，
    // 调度器扫描后又无条件唤醒等待者，两者会持续空转。
    thread::sleep(Duration::from_millis(150));
    let scans_before = probe.scan_count();
    let notifications_before = probe.notification_count();
    thread::sleep(Duration::from_millis(250));
    let scans_delta = probe.scan_count() - scans_before;
    let notifications_delta = probe.notification_count() - notifications_before;

    // 正常情况下调度器只按 dirty_scan_interval（100ms）周期性扫描，等待者
    // 也不再重复唤醒；空转时这里会是成千上万次。用宽松上界避免依赖精确时间。
    assert!(
        scans_delta <= 6,
        "scheduler kept scanning while the flush could not progress: {scans_delta} scans"
    );
    assert!(
        notifications_delta <= 6,
        "waiters kept waking the scheduler without progress: {notifications_delta} notifications"
    );

    gate.open(HookPoint::BeforeRightWrite);
    gate.release_all_current(HookPoint::BeforeRightWrite);
    waiter.join().unwrap().unwrap();
    assert_eq!(right.storage_slice(0, 8), vec![7u8; 8]);
}

#[test]
fn flush_and_wait_flushes_resident_and_pending_data() {
    let (cache, right) = cache_with(8, 64);
    cache.read_at(0, &mut [0u8; 1]).unwrap();
    cache.write_at(1, &[10, 11]).unwrap();
    cache.write_at(8, &[20, 21, 22]).unwrap();

    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    let storage = right.storage_slice(0, 16);
    assert_eq!(&storage[..4], &[0, 10, 11, 3]);
    assert_eq!(&storage[8..11], &[20, 21, 22]);
    assert!(!cache.has_dirty_data());
}

#[test]
fn adjacent_partial_writes_merge_inside_the_merge_window() {
    let mut config = test_config(8);
    config.dirty_scan_interval = Duration::from_millis(100);
    config.flush_merge_ttl = Duration::from_millis(300);
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_at(0, &[1, 2]).unwrap();
    cache.write_at(2, &[3, 4]).unwrap();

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

    cache.write_at(0, &[1]).unwrap();
    cache.write_at(4, &[2]).unwrap();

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
    cache.write_at(2, &[9u8; 12]).unwrap();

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

    cache.write_at(0, &[5u8; 8]).unwrap();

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

    cache.write_at(0, &[1u8; 64 * 1024]).unwrap();
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    assert_eq!(write_calls(&right.take_log()), vec![(0, 64 * 1024)]);
    assert!(right.storage_slice(0, 16) == vec![1u8; 16]);
}
