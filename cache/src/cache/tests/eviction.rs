use super::*;

#[test]
fn dirty_eviction_reads_temp_without_second_remote_read() {
    let temp_dir = TestTempDir::new();
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 1;
    config.dirty_scan_interval = Duration::from_secs(60);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right.clone()).unwrap();
    let temp_path = cache.temp_store().path_for_block(0);

    cache.write_locked(4, &[200, 201, 202]).unwrap();
    cache.read_locked(32, &mut [0u8; 1]).unwrap();

    assert!(!temp_path.is_file());
    {
        let state = cache.state.lock().unwrap();
        assert!(state.resident.get(0).is_none());
        assert!(state.pre_write.lookup(0).is_some());
        assert!(state.temp_catalog.spilled_dirty.is_empty());
    }

    let mut buffer = [0u8; 8];
    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer[..], &[0, 1, 2, 3, 200, 201, 202, 7]);
    {
        let state = cache.state.lock().unwrap();
        assert!(state.pre_write.lookup(0).is_none());
        assert!(state.resident.get(0).is_some());
        assert!(state.temp_catalog.spilled_dirty.is_empty());
    }
    assert_eq!(
        right.take_calls(),
        vec![
            IoCall::Read {
                offset: 32,
                length: 32
            },
            IoCall::Read {
                offset: 0,
                length: 32
            }
        ]
    );
}

#[test]
fn dirty_eviction_preserves_dirty_ranges_when_temp_write_fails() {
    let temp_dir = TestTempDir::new();
    let right = MockAtIo::with_len(128);
    let temp_failures = TempFailureController::new();
    temp_failures.fail_once(
        TempFaultOperation::Write,
        Some(0),
        std::io::ErrorKind::PermissionDenied,
    );
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 1;
    config.dirty_scan_interval = Duration::from_secs(60);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache =
        Cache::new_for_test_with_temp_failures(config, right, TestHooks::default(), temp_failures)
            .unwrap();

    cache.write_locked(4, &[200, 201, 202]).unwrap();
    cache.read_locked(32, &mut [0u8; 1]).unwrap();

    let state = cache.state.lock().unwrap();
    assert!(state.resident.get(0).is_none());
    assert_eq!(state.pre_write.len(), 1);
    let lookup = state.pre_write.lookup(0).unwrap();
    assert_eq!(lookup.valid_len, 32);
    assert!(!lookup.is_full_block);
    assert!(state.temp_catalog.spilled_dirty.is_empty());
}

#[test]
fn clean_victim_miss_bypasses_full_temp() {
    let temp_dir = TestTempDir::new();
    let right = MockAtIo::with_len(160);
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 1;
    config.dirty_scan_interval = Duration::from_secs(60);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Arc::new(Cache::new(config, right.clone()).unwrap());

    cache.write_locked(4, &[200, 201, 202]).unwrap();
    cache.read_locked(32, &mut [0u8; 1]).unwrap();
    right.take_calls();

    let (tx, rx) = mpsc::channel();
    let read_cache = Arc::clone(&cache);
    let read_thread = thread::spawn(move || {
        let mut buffer = [0u8; 1];
        read_cache.read_locked(64, &mut buffer).unwrap();
        tx.send(buffer[0]).unwrap();
    });

    assert_eq!(rx.recv_timeout(Duration::from_millis(200)).unwrap(), 64);
    read_thread.join().unwrap();

    assert_eq!(
        right.take_calls(),
        vec![IoCall::Read {
            offset: 64,
            length: 32
        }]
    );
    let state = cache.state.lock().unwrap();
    assert_eq!(state.waiters.foreground_dirty_eviction_waiters, 0);
    assert!(state.pre_write.lookup(0).is_some());
    assert!(state.temp_catalog.spilled_dirty.is_empty());
    assert!(state.resident.get(1).is_none());
    assert!(state.resident.get(2).is_some());
}

#[test]
fn dirty_victim_miss_waits_for_temp_release_then_loads_remote() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let temp_dir = TestTempDir::new();
    let right = MockAtIo::with_len(160);
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 1;
    config.dirty_scan_interval = Duration::from_secs(60);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    {
        let mut state = cache.state.lock().unwrap();
        state
            .resident
            .patch_ready_block(0, 0..3, &[0xA0, 0xA1, 0xA2])
            .unwrap();
    }
    cache.read_locked(32, &mut [0u8; 1]).unwrap();
    {
        let mut state = cache.state.lock().unwrap();
        state
            .resident
            .patch_ready_block(1, 4..6, &[210, 211])
            .unwrap();
    }
    right.take_calls();
    assert!(gate.wait_until_reached(
        HookPoint::BeforeRightWrite,
        1,
        Duration::from_secs(2)
    ));

    let (tx, rx) = mpsc::channel();
    let read_cache = Arc::clone(&cache);
    let read_thread = thread::spawn(move || {
        let mut buffer = [0u8; 1];
        read_cache.read_locked(64, &mut buffer).unwrap();
        tx.send(buffer[0]).unwrap();
    });

    wait_until(Duration::from_secs(1), || {
        cache
            .state
            .lock()
            .unwrap()
            .waiters
            .foreground_dirty_eviction_waiters
            == 1
    });
    assert!(rx.recv_timeout(Duration::from_millis(100)).is_err());
    assert!(!right.calls_snapshot().iter().any(|call| {
        matches!(
            call,
            IoCall::Read {
                offset: 64,
                length: 32
            }
        )
    }));

    gate.release_one(HookPoint::BeforeRightWrite);

    assert_eq!(rx.recv_timeout(Duration::from_secs(2)).unwrap(), 64);
    read_thread.join().unwrap();

    let calls = right.take_calls();
    assert!(calls.contains(&IoCall::Write {
        offset: 0,
        length: 32
    }));
    assert!(calls.contains(&IoCall::Read {
        offset: 64,
        length: 32
    }));
    assert_eq!(
        calls.iter()
            .filter(|call| matches!(call, IoCall::Read { offset: 64, length: 32 }))
            .count(),
        1
    );
    let state = cache.state.lock().unwrap();
    assert_eq!(state.waiters.foreground_dirty_eviction_waiters, 0);
    assert_eq!(
        state.temp_catalog.spilled_dirty.get(&1),
        Some(&SpilledDirty {
            valid_len: 32,
            lifecycle: TempLifecycle::Alive,
            reader_count: 0,
        })
    );
    assert!(state.resident.get(2).is_some());
    drop(state);
    gate.open(HookPoint::BeforeRightWrite);
    cache.wait_for_quiesce(Duration::from_secs(2)).unwrap();
}

#[test]
fn resident_hits_continue_while_dirty_eviction_waits() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let temp_dir = TestTempDir::new();
    let right = MockAtIo::with_len(192);
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 1;
    config.lru_capacity_blocks = 1;
    config.dirty_scan_interval = Duration::from_secs(60);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    cache.read_locked(96, &mut [0u8; 1]).unwrap();
    cache.read_locked(96, &mut [0u8; 1]).unwrap();
    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    {
        let mut state = cache.state.lock().unwrap();
        state
            .resident
            .patch_ready_block(0, 0..3, &[0xA0, 0xA1, 0xA2])
            .unwrap();
    }
    cache.read_locked(32, &mut [0u8; 1]).unwrap();
    {
        let mut state = cache.state.lock().unwrap();
        state
            .resident
            .patch_ready_block(1, 4..6, &[210, 211])
            .unwrap();
    }
    right.take_calls();
    assert!(gate.wait_until_reached(
        HookPoint::BeforeRightWrite,
        1,
        Duration::from_secs(2)
    ));

    let waiting_cache = Arc::clone(&cache);
    let waiting_thread = thread::spawn(move || {
        let mut buffer = [0u8; 1];
        waiting_cache.read_locked(64, &mut buffer).unwrap();
    });

    wait_until(Duration::from_secs(1), || {
        cache
            .state
            .lock()
            .unwrap()
            .waiters
            .foreground_dirty_eviction_waiters
            == 1
    });

    let (tx, rx) = mpsc::channel();
    let hit_cache = Arc::clone(&cache);
    let hit_thread = thread::spawn(move || {
        let mut buffer = [0u8; 4];
        hit_cache.read_locked(96, &mut buffer).unwrap();
        hit_cache.write_locked(100, &[250, 251]).unwrap();
        tx.send(buffer).unwrap();
    });

    assert_eq!(
        rx.recv_timeout(Duration::from_millis(200)).unwrap(),
        [96, 97, 98, 99]
    );
    hit_thread.join().unwrap();

    gate.release_one(HookPoint::BeforeRightWrite);
    waiting_thread.join().unwrap();

    let mut verify = [0u8; 8];
    cache.read_locked(96, &mut verify).unwrap();
    assert_eq!(&verify[..], &[96, 97, 98, 99, 250, 251, 102, 103]);
    gate.open(HookPoint::BeforeRightWrite);
}

#[test]
fn worker_snapshot_creation_yields_to_foreground_temp_waiters() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let temp_dir = TestTempDir::new();
    let right = MockAtIo::with_len(192);
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 1;
    config.lru_capacity_blocks = 1;
    config.dirty_scan_interval = Duration::from_secs(60);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    cache.read_locked(96, &mut [0u8; 1]).unwrap();
    cache.read_locked(96, &mut [0u8; 1]).unwrap();
    cache.write_locked(100, &[250, 251]).unwrap();
    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    {
        let mut state = cache.state.lock().unwrap();
        state
            .resident
            .patch_ready_block(0, 0..3, &[0xA0, 0xA1, 0xA2])
            .unwrap();
    }
    cache.read_locked(32, &mut [0u8; 1]).unwrap();
    {
        let mut state = cache.state.lock().unwrap();
        state
            .resident
            .patch_ready_block(1, 4..6, &[210, 211])
            .unwrap();
    }
    right.take_calls();
    assert!(gate.wait_until_reached(
        HookPoint::BeforeRightWrite,
        1,
        Duration::from_secs(2)
    ));

    let waiting_cache = Arc::clone(&cache);
    let waiting_thread = thread::spawn(move || {
        let mut buffer = [0u8; 1];
        waiting_cache.read_locked(64, &mut buffer).unwrap();
    });

    wait_until(Duration::from_secs(1), || {
        cache
            .state
            .lock()
            .unwrap()
            .waiters
            .foreground_dirty_eviction_waiters
            == 1
    });

    {
        let mut state = cache.state.lock().unwrap();
        let created = Cache::<MockAtIo>::create_snapshot_temp_locked(
            cache.config(),
            &mut state,
            cache.temp_store(),
        )
        .unwrap();
        assert!(!created);
        assert!(!state.temp_catalog.resident_temp.contains_key(&3));
    }
    gate.release_one(HookPoint::BeforeRightWrite);
    waiting_thread.join().unwrap();

    let state = cache.state.lock().unwrap();
    assert!(!state.temp_catalog.resident_temp.contains_key(&3));
    drop(state);
    gate.open(HookPoint::BeforeRightWrite);
}

#[test]
fn stop_requested_wakes_dirty_eviction_waiters() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let temp_dir = TestTempDir::new();
    let right = MockAtIo::with_len(160);
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 1;
    config.dirty_scan_interval = Duration::from_secs(60);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Arc::new(
        Cache::new_for_test(config, right, TestHooks::with_gate(gate.clone())).unwrap(),
    );

    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    {
        let mut state = cache.state.lock().unwrap();
        state
            .resident
            .patch_ready_block(0, 0..3, &[0xA0, 0xA1, 0xA2])
            .unwrap();
    }
    cache.read_locked(32, &mut [0u8; 1]).unwrap();
    {
        let mut state = cache.state.lock().unwrap();
        state
            .resident
            .patch_ready_block(1, 4..6, &[210, 211])
            .unwrap();
    }
    assert!(gate.wait_until_reached(
        HookPoint::BeforeRightWrite,
        1,
        Duration::from_secs(2)
    ));

    let (tx, rx) = mpsc::channel();
    let waiting_cache = Arc::clone(&cache);
    let waiting_thread = thread::spawn(move || {
        let mut buffer = [0u8; 1];
        let result = waiting_cache.read_locked(64, &mut buffer);
        tx.send(result).unwrap();
    });

    wait_until(Duration::from_secs(1), || {
        cache
            .state
            .lock()
            .unwrap()
            .waiters
            .foreground_dirty_eviction_waiters
            == 1
    });

    {
        let mut state = cache.state.lock().unwrap();
        state.stop_requested = true;
    }
    cache.notify_runtime_waiters_and_workers();

    assert_eq!(
        rx.recv_timeout(Duration::from_secs(2)).unwrap(),
        Err(CacheError::Stopped)
    );
    waiting_thread.join().unwrap();
    assert_eq!(
        cache
            .state
            .lock()
            .unwrap()
            .waiters
            .foreground_dirty_eviction_waiters,
        0
    );
    gate.open(HookPoint::BeforeRightWrite);
}
