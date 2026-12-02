use super::*;

#[test]
fn diagnostic_snapshot_reports_flush_pending_state() {
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(held_config(8), right).unwrap();
    cache.write_locked(2, &[1, 2, 3]).unwrap();

    // `try_snapshot` 用 try_lock：刚提交完时调度器可能正持有状态锁，
    // 这一拍会报 state_available=false。重试到拿到状态为止，断言不放宽。
    let handle = cache.diagnostic_handle();
    let deadline = std::time::Instant::now() + Duration::from_secs(1);
    let snapshot = loop {
        let snapshot = handle.try_snapshot();
        if snapshot.state_available || std::time::Instant::now() >= deadline {
            break snapshot;
        }
        thread::yield_now();
    };
    assert!(snapshot.state_available);
    assert!(snapshot.cache_alive);
    assert_eq!(snapshot.dirty_block_count, 1);
    assert_eq!(snapshot.flush_pending_range_count, 1);
    assert_eq!(snapshot.flush_pending_bytes, 3);
    assert_eq!(snapshot.flush_pending_limit_bytes, 64 * 1024);
    assert_eq!(snapshot.flush_inflight_range_count, 0);
    // TTL 还没到，所以有 pending 但没有到期范围。
    assert_eq!(snapshot.flush_due_range_count, 0);
}

#[test]
fn diagnostic_snapshot_reports_inflight_flush_ranges() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let mut config = test_config(8);
    config.large_write_bypass_bytes = 16;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new_for_test(config, right, TestHooks::with_gate(gate.clone())).unwrap();

    cache.write_locked(0, &[4u8; 16]).unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(1)));

    let snapshot = cache.diagnostic_handle().try_snapshot();
    assert_eq!(snapshot.flush_inflight_range_count, 1);
    assert_eq!(snapshot.flush_inflight_bytes, 16);
    assert_eq!(snapshot.dirty_block_count, 2);

    gate.open(HookPoint::BeforeRightWrite);
    gate.release_all_current(HookPoint::BeforeRightWrite);
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    let snapshot = cache.diagnostic_handle().try_snapshot();
    assert_eq!(snapshot.flush_inflight_range_count, 0);
    assert_eq!(snapshot.dirty_block_count, 0);
}
