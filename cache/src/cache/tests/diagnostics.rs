use super::*;

#[test]
fn diagnostic_snapshot_reports_flush_pending_state() {
    let right = MemoryByteIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(held_config(8), right).unwrap();
    cache.write_at(2, &[1, 2, 3]).unwrap();

    let snapshot = state_snapshot(&cache);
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
    let right = MemoryByteIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new_for_test(config, right, TestHooks::with_gate(gate.clone())).unwrap();

    cache.write_at(0, &[4u8; 16]).unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(1)));

    let snapshot = state_snapshot(&cache);
    assert_eq!(snapshot.flush_inflight_range_count, 1);
    assert_eq!(snapshot.flush_inflight_bytes, 16);
    assert_eq!(snapshot.dirty_block_count, 2);

    gate.open(HookPoint::BeforeRightWrite);
    gate.release_all_current(HookPoint::BeforeRightWrite);
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    let snapshot = state_snapshot(&cache);
    assert_eq!(snapshot.flush_inflight_range_count, 0);
    assert_eq!(snapshot.dirty_block_count, 0);
}

// 诊断不等待锁；测试需要观察主状态时显式重采样，不能把不可用当成 0。
fn state_snapshot(cache: &Cache<MemoryByteIo>) -> crate::CacheDiagnosticSnapshot {
    let handle = cache.diagnostic_handle();
    let deadline = std::time::Instant::now() + Duration::from_secs(2);
    loop {
        let snapshot = handle.try_snapshot();
        if snapshot.state_available {
            return snapshot;
        }
        assert!(std::time::Instant::now() < deadline);
        thread::yield_now();
    }
}
