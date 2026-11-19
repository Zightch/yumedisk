use super::*;

#[test]
fn worker_flushes_resident_dirty_and_removes_temp() {
    let temp_dir = TestTempDir::new();
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.dirty_scan_interval = Duration::from_millis(20);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right.clone()).unwrap();
    let temp_path = cache.temp_store().path_for_block(0);

    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    cache.write_locked(4, &[200, 201, 202]).unwrap();

    wait_until(Duration::from_secs(2), || {
        let state = cache.state.lock().unwrap();
        let entry = match state.resident.get(0) {
            Some(entry) => entry,
            None => return false,
        };
        !state.temp_catalog.resident_temp.contains_key(&0)
            && entry.state.dirty_ranges.is_empty()
            && !temp_path.exists()
            && right.storage_slice(0, 8) == vec![0, 1, 2, 3, 200, 201, 202, 7]
    });

    let calls = right.take_calls();
    assert!(calls.contains(&IoCall::Read {
        offset: 0,
        length: 32,
    }));
    assert!(calls.contains(&IoCall::Write {
        offset: 0,
        length: 32,
    }));
}

#[test]
fn spilled_dirty_read_hits_temp_while_flush_is_in_progress() {
    let temp_dir = TestTempDir::with_prefix("cache-spilled-dirty-window");
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 1;
    config.dirty_scan_interval = Duration::from_millis(20);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );
    let block = patterned_bytes(32, 0xA0);
    cache.write_locked(0, &block).unwrap();
    right.take_calls();

    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(2)));

    let (tx, rx) = mpsc::channel();
    let read_cache = Arc::clone(&cache);
    let read_thread = thread::spawn(move || {
        let mut buffer = [0u8; 8];
        let result = read_cache.read_locked(0, &mut buffer).map(|_| buffer);
        tx.send(result).unwrap();
    });

    let buffer = rx.recv_timeout(Duration::from_secs(2)).unwrap().unwrap();
    read_thread.join().unwrap();

    assert_eq!(&buffer[..], &block[..8]);
    assert!(right.calls_snapshot().is_empty());
    assert_eq!(right.storage_slice(0, 8), vec![0, 1, 2, 3, 4, 5, 6, 7]);
    {
        let state = cache.state.lock().unwrap();
        assert_eq!(
            state.temp_catalog.spilled_dirty.get(&0),
            Some(&SpilledDirty {
                valid_len: 32,
                lifecycle: TempLifecycle::Alive,
                reader_count: 0,
            })
        );
    }
    assert!(right.take_calls().is_empty());

    gate.open(HookPoint::BeforeRightWrite);
    cache.wait_for_quiesce(Duration::from_secs(2)).unwrap();
}

#[test]
fn flush_and_wait_forces_worker_scan_before_interval() {
    let temp_dir = TestTempDir::new();
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.dirty_scan_interval = Duration::from_secs(60);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_locked(4, &[200, 201, 202]).unwrap();
    cache.flush_and_wait(Duration::from_secs(2)).unwrap();

    assert_eq!(
        right.storage_slice(0, 8),
        vec![0, 1, 2, 3, 200, 201, 202, 7]
    );
    let calls = right.take_calls();
    assert!(calls.contains(&IoCall::Read {
        offset: 0,
        length: 32,
    }));
    assert!(calls.contains(&IoCall::Write {
        offset: 0,
        length: 32,
    }));
}

#[test]
fn flush_and_wait_drains_partial_pre_write() {
    let temp_dir = TestTempDir::with_prefix("cache-prewrite-flush");
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.dirty_scan_interval = Duration::from_secs(60);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_locked(4, &[200, 201, 202]).unwrap();
    {
        let state = cache.state.lock().unwrap();
        assert!(state.pre_write.lookup(0).is_some());
        assert!(state.temp_catalog.spilled_dirty.is_empty());
    }

    cache.flush_and_wait(Duration::from_secs(2)).unwrap();

    let state = cache.state.lock().unwrap();
    assert!(state.pre_write.lookup(0).is_none());
    assert!(state.temp_catalog.spilled_dirty.is_empty());
    assert!(state.resident.get(0).is_none());
    drop(state);
    assert!(right.take_calls().contains(&IoCall::Write {
        offset: 0,
        length: 32,
    }));
}

#[test]
fn worker_retries_failed_snapshot_flush_and_keeps_temp_until_success() {
    let temp_dir = TestTempDir::new();
    let right = MockAtIo::new(
        test_bytes(128),
        Duration::ZERO,
        Duration::from_millis(120),
        1,
    );
    let mut config = test_config(32);
    config.dirty_scan_interval = Duration::from_millis(80);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right.clone()).unwrap();
    let temp_path = cache.temp_store().path_for_block(0);

    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    cache.write_locked(4, &[200, 201, 202]).unwrap();

    wait_until(Duration::from_secs(2), || {
        let state = cache.state.lock().unwrap();
        let entry = match state.resident.get(0) {
            Some(entry) => entry,
            None => return false,
        };
        state.temp_catalog.resident_temp.contains_key(&0)
            && entry.state.dirty_ranges.is_empty()
            && temp_path.is_file()
            && right.storage_slice(0, 8) == vec![0, 1, 2, 3, 4, 5, 6, 7]
    });

    wait_until(Duration::from_secs(2), || {
        let state = cache.state.lock().unwrap();
        let entry = match state.resident.get(0) {
            Some(entry) => entry,
            None => return false,
        };
        !state.temp_catalog.resident_temp.contains_key(&0)
            && entry.state.dirty_ranges.is_empty()
            && !temp_path.exists()
            && right.storage_slice(0, 8) == vec![0, 1, 2, 3, 200, 201, 202, 7]
    });

    let write_count = right
        .take_calls()
        .into_iter()
        .filter(|call| {
            matches!(
                call,
                IoCall::Write {
                    offset: 0,
                    length: 32
                }
            )
        })
        .count();
    assert_eq!(write_count, 2);
}

#[test]
fn worker_retries_after_temp_delete_failure_and_clears_snapshot() {
    let temp_dir = TestTempDir::with_prefix("cache-temp-delete-worker");
    let right = MemoryAtIo::from_bytes(32, test_bytes(128));
    let temp_failures = TempFailureController::new();
    let rule_id = temp_failures.fail_persistently(
        TempFaultOperation::Delete,
        Some(0),
        std::io::ErrorKind::PermissionDenied,
    );
    let mut config = test_config(32);
    config.dirty_scan_interval = Duration::from_millis(20);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new_for_test_with_temp_failures(
        config,
        right.clone(),
        TestHooks::default(),
        temp_failures.clone(),
    )
    .unwrap();
    let temp_path = cache.temp_store().path_for_block(0);

    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    cache.write_locked(4, &[200, 201, 202]).unwrap();

    wait_until(Duration::from_secs(2), || {
        let state = cache.state.lock().unwrap();
        let entry = match state.resident.get(0) {
            Some(entry) => entry,
            None => return false,
        };
        state.temp_catalog.resident_temp.contains_key(&0)
            && entry.state.dirty_ranges.is_empty()
            && temp_path.is_file()
            && right.storage_slice(0, 8) == vec![0, 1, 2, 3, 200, 201, 202, 7]
    });

    assert!(cache.temp_store().path_for_block(0).exists());
    assert!(
        cache
            .state
            .lock()
            .unwrap()
            .temp_catalog
            .resident_temp
            .contains_key(&0)
    );
    assert!(
        cache
            .state
            .lock()
            .unwrap()
            .resident
            .get(0)
            .unwrap()
            .state
            .dirty_ranges
            .is_empty()
    );
    assert!(temp_failures.clear_rule(rule_id));

    wait_until(Duration::from_secs(2), || {
        let state = cache.state.lock().unwrap();
        let entry = match state.resident.get(0) {
            Some(entry) => entry,
            None => return false,
        };
        !state.temp_catalog.resident_temp.contains_key(&0)
            && entry.state.dirty_ranges.is_empty()
            && !temp_path.exists()
            && right.storage_slice(0, 8) == vec![0, 1, 2, 3, 200, 201, 202, 7]
    });

    let write_count = right
        .take_log()
        .into_iter()
        .filter(|entry| {
            entry.operation == IoOperation::Write && entry.offset == 0 && entry.length == 32
        })
        .count();
    assert_eq!(write_count, 1);
}

#[test]
fn worker_flushes_spilled_dirty_and_clears_spilled_entry() {
    let temp_dir = TestTempDir::new();
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 1;
    config.dirty_scan_interval = Duration::from_millis(20);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right.clone()).unwrap();
    let temp_path = cache.temp_store().path_for_block(0);

    let block = patterned_bytes(32, 0xA0);
    cache.write_locked(0, &block).unwrap();

    wait_until(Duration::from_secs(2), || {
        let state = cache.state.lock().unwrap();
        state.temp_catalog.spilled_dirty.is_empty()
            && !temp_path.exists()
            && right.storage_slice(0, 8) == block[..8]
    });

    let mut buffer = [0u8; 8];
    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer[..], &block[..8]);
    assert!(right.take_calls().contains(&IoCall::Write {
        offset: 0,
        length: 32,
    }));
}

#[test]
fn spilled_rehydrate_reads_temp_while_worker_flushes() {
    let temp_dir = TestTempDir::new();
    let right = MockAtIo::with_write_delay(128, Duration::from_millis(150));
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 1;
    config.dirty_scan_interval = Duration::from_millis(20);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Arc::new(Cache::new(config, right.clone()).unwrap());

    let block = patterned_bytes(32, 0xA0);
    cache.write_locked(0, &block).unwrap();

    wait_until(Duration::from_secs(2), || {
        cache
            .state
            .lock()
            .unwrap()
            .temp_catalog
            .active_temp_ops
            .get(&0)
            == Some(&ActiveTempOp {
                kind: TempOpKind::Flush,
                claims_new_live_slot: false,
            })
    });

    let (tx, rx) = mpsc::channel();
    let read_cache = Arc::clone(&cache);
    let read_thread = thread::spawn(move || {
        let mut buffer = [0u8; 8];
        read_cache.read_locked(0, &mut buffer).unwrap();
        tx.send(buffer).unwrap();
    });

    let buffer = rx.recv_timeout(Duration::from_secs(2)).unwrap();
    read_thread.join().unwrap();

    assert_eq!(right.storage_slice(0, 8), vec![0, 1, 2, 3, 4, 5, 6, 7]);
    assert_eq!(&buffer[..], &block[..8]);

    let calls = right.take_calls();
    assert!(calls.contains(&IoCall::Write {
        offset: 0,
        length: 32,
    }));
    assert_eq!(
        calls
            .iter()
            .filter(|call| {
                matches!(
                    call,
                    IoCall::Read {
                        offset: 0,
                        length: 32
                    }
                )
            })
            .count(),
        0
    );
}

#[test]
fn spilled_rehydrate_reads_temp_with_gate_while_worker_flushes() {
    let temp_dir = TestTempDir::with_prefix("cache-rehydrate-gate");
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 1;
    config.dirty_scan_interval = Duration::from_millis(20);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    let block = patterned_bytes(32, 0xA0);
    cache.write_locked(0, &block).unwrap();
    right.take_calls();

    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(2)));

    let (tx, rx) = mpsc::channel();
    let read_cache = Arc::clone(&cache);
    let read_thread = thread::spawn(move || {
        let mut buffer = [0u8; 8];
        let result = read_cache.read_locked(0, &mut buffer).map(|_| buffer);
        tx.send(result).unwrap();
    });

    let buffer = rx.recv_timeout(Duration::from_secs(2)).unwrap().unwrap();
    read_thread.join().unwrap();

    assert!(right.calls_snapshot().is_empty());
    assert_eq!(gate.arrival_count(HookPoint::BeforeRightWrite), 1);

    assert_eq!(&buffer[..], &block[..8]);
    assert!(right.take_calls().is_empty());

    gate.open(HookPoint::BeforeRightWrite);
    cache.wait_for_quiesce(Duration::from_secs(2)).unwrap();
}

#[test]
fn spilled_dirty_read_misses_temp_after_ack_before_retire() {
    let temp_dir = TestTempDir::with_prefix("cache-spilled-dirty-ack-window");
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::AfterTempRightWriteAckBeforeRetire);
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 1;
    config.dirty_scan_interval = Duration::from_millis(20);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );
    let block = patterned_bytes(32, 0xA0);
    cache.write_locked(0, &block).unwrap();
    right.take_calls();

    assert!(gate.wait_until_reached(
        HookPoint::AfterTempRightWriteAckBeforeRetire,
        1,
        Duration::from_secs(2)
    ));
    {
        let state = cache.state.lock().unwrap();
        assert!(state.temp_catalog.spilled_dirty.contains_key(&0));
        assert!(!state.temp_catalog.active_temp_ops.contains_key(&0));
        assert_eq!(
            state.temp_catalog.spilled_dirty.get(&0),
            Some(&SpilledDirty {
                valid_len: 32,
                lifecycle: TempLifecycle::DeadPendingDelete,
                reader_count: 0,
            })
        );
    }

    let (tx, rx) = mpsc::channel();
    let read_cache = Arc::clone(&cache);
    let read_thread = thread::spawn(move || {
        let mut buffer = [0u8; 8];
        let result = read_cache.read_locked(0, &mut buffer).map(|_| buffer);
        tx.send(result).unwrap();
    });

    let buffer = rx.recv_timeout(Duration::from_secs(2)).unwrap().unwrap();
    read_thread.join().unwrap();

    assert_eq!(&buffer[..], &block[..8]);
    assert_eq!(
        cache
            .state
            .lock()
            .unwrap()
            .temp_catalog
            .spilled_dirty
            .get(&0),
        Some(&SpilledDirty {
            valid_len: 32,
            lifecycle: TempLifecycle::DeadPendingDelete,
            reader_count: 0,
        })
    );

    let calls = right.take_calls();
    assert_eq!(
        calls,
        vec![
            IoCall::Write {
                offset: 0,
                length: 32
            },
            IoCall::Read {
                offset: 0,
                length: 32
            }
        ]
    );

    gate.release_one(HookPoint::AfterTempRightWriteAckBeforeRetire);
    cache.wait_for_quiesce(Duration::from_secs(2)).unwrap();
}

#[test]
fn spilled_dirty_write_miss_installs_from_temp_without_remote_read() {
    let temp_dir = TestTempDir::with_prefix("cache-spilled-dirty-write-temp-hit");
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 1;
    config.dirty_scan_interval = Duration::from_millis(20);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    let block = patterned_bytes(32, 0xA0);
    cache.write_locked(0, &block).unwrap();
    right.take_calls();

    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(2)));

    cache.write_locked(5, &[150, 151]).unwrap();

    let mut buffer = [0u8; 8];
    cache.read_locked(0, &mut buffer).unwrap();
    let mut expected = block[..8].to_vec();
    expected[5] = 150;
    expected[6] = 151;
    assert_eq!(&buffer[..], expected.as_slice());

    assert!(right.calls_snapshot().is_empty());

    gate.open(HookPoint::BeforeRightWrite);
    cache.wait_for_quiesce(Duration::from_secs(2)).unwrap();
}

#[test]
fn worker_drains_expired_pre_write_without_flush_request() {
    let temp_dir = TestTempDir::with_prefix("cache-prewrite-natural-ttl");
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.dirty_scan_interval = Duration::from_millis(20);
    config.pre_write_ttl = Duration::from_millis(100);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_locked(4, &[200, 201, 202]).unwrap();
    {
        let state = cache.state.lock().unwrap();
        assert!(state.pre_write.lookup(0).is_some());
        assert!(!state.force_flush_requested);
    }

    wait_until(Duration::from_secs(2), || {
        let state = cache.state.lock().unwrap();
        state.pre_write.lookup(0).is_none()
            && state.temp_catalog.spilled_dirty.is_empty()
            && state.temp_catalog.resident_temp.is_empty()
    });

    assert_eq!(
        right.storage_slice(0, 8),
        vec![0, 1, 2, 3, 200, 201, 202, 7]
    );
}

#[test]
fn activity_is_busy_while_failed_temp_flush_retries() {
    let temp_dir = TestTempDir::with_prefix("cache-flush-failure-busy");
    let failures = IoFailureController::new();
    let rule_id =
        failures.fail_persistently(IoOperation::Write, Some(0), CacheError::NotImplemented);
    let right =
        MemoryAtIo::with_failures(32, test_bytes(128), IoTimings::default(), failures.clone());
    let mut config = test_config(32);
    config.dirty_scan_interval = Duration::from_millis(20);
    config.pre_write_ttl = Duration::from_millis(100);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_locked(4, &[200, 201, 202]).unwrap();

    wait_until(Duration::from_secs(2), || {
        let state = cache.state.lock().unwrap();
        state.temp_catalog.spilled_dirty.get(&0)
            == Some(&SpilledDirty {
                valid_len: 32,
                lifecycle: TempLifecycle::Alive,
                reader_count: 0,
            })
    });

    let snapshot = cache.activity_snapshot();
    assert_eq!(snapshot.dirty_block_count, 1);
    assert!(snapshot.is_busy());
    assert_eq!(right.storage_slice(0, 8), vec![0, 1, 2, 3, 4, 5, 6, 7]);

    assert!(failures.clear_rule(rule_id));
    cache.wait_for_quiesce(Duration::from_secs(2)).unwrap();

    let snapshot = cache.activity_snapshot();
    assert_eq!(snapshot.dirty_block_count, 0);
    assert!(!snapshot.is_busy());
    assert_eq!(
        right.storage_slice(0, 8),
        vec![0, 1, 2, 3, 200, 201, 202, 7]
    );
}
