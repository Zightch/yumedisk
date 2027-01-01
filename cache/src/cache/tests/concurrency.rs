use super::*;

#[test]
fn single_sender_does_not_serialize_backend_reads() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let mut config = test_config(8);
    config.flush_io_parallelism = 1;
    let cache = Arc::new(
        Cache::new_for_test(
            config,
            MemoryByteIo::from_bytes(8, test_bytes(64)),
            TestHooks::with_gate(gate.clone()),
        )
        .unwrap(),
    );
    cache.write_at(0, &[9; 8]).unwrap();
    let started = gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(2));
    let reader = cache.clone();
    let read = thread::spawn(move || {
        let mut data = [0; 8];
        reader.read_at(16, &mut data).unwrap();
        data
    });
    let concurrent = gate.wait_until_reached(HookPoint::AfterRightRead, 1, Duration::from_secs(2));
    gate.open(HookPoint::BeforeRightWrite);
    assert_eq!(read.join().unwrap(), test_bytes(24)[16..]);
    assert!(started && concurrent);
    cache.flush_and_wait(Duration::from_secs(2)).unwrap();
}

#[test]
fn reads_and_writes_share_four_permits_even_with_more_senders() {
    let gate = Arc::new(ManualGateController::new());
    for point in [HookPoint::AfterRightRead, HookPoint::AfterRightWrite] {
        gate.open(point);
    }
    let mut config = test_config(8);
    config.flush_io_parallelism = 8;
    config.large_read_bypass_bytes = 8;
    let cache = Arc::new(
        Cache::new_for_test(
            config,
            MemoryByteIo::from_bytes(8, test_bytes(128)),
            TestHooks::with_gate(gate.clone()),
        )
        .unwrap(),
    );
    cache.write_at(0, &[9; 8]).unwrap();
    let started = gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(2));
    let readers: Vec<_> = (1..=8)
        .map(|index| {
            let cache = cache.clone();
            thread::spawn(move || cache.read_at(index * 8, &mut [0; 8]).unwrap())
        })
        .collect();
    let concurrent = gate.wait_until_reached(HookPoint::BeforeRightRead, 3, Duration::from_secs(2));
    gate.open(HookPoint::BeforeRightWrite);
    gate.open(HookPoint::BeforeRightRead);
    for reader in readers {
        reader.join().unwrap();
    }
    assert!(started && concurrent);
    assert_eq!(
        cache.heavy_io_stats_snapshot().gate.peak_global_in_flight,
        4
    );
}

#[test]
fn periodic_scan_is_not_starved_by_wakeups() {
    let mut config = held_config(8);
    config.dirty_scan_interval = Duration::from_millis(100);
    let cache = Cache::new(config, MemoryByteIo::from_bytes(8, test_bytes(64))).unwrap();
    cache.read_at(0, &mut [0; 1]).unwrap();
    cache.write_at(1, &[8]).unwrap();
    let start = std::time::Instant::now();
    while start.elapsed() < Duration::from_secs(2) {
        if !cache.debug_snapshot().flush_ranges.is_empty() {
            return;
        }
        cache.runtime.producer_changed.notify_one();
        thread::sleep(Duration::from_millis(5));
    }
    panic!("resident scan was starved by notifications");
}

#[test]
fn diagnostic_handle_is_weak_and_does_not_wait_for_state() {
    let (cache, _) = cache_with(8, 64);
    let handle = cache.diagnostic_handle();
    let lock = cache.runtime.state.lock().unwrap();
    let snapshot = handle.try_snapshot();
    assert!(snapshot.cache_alive);
    assert!(!snapshot.state_available);
    drop(lock);
    drop(cache);
    assert!(!handle.try_snapshot().cache_alive);
}
