use super::*;

#[test]
fn concurrent_same_block_miss_loads_backend_once() {
    let right = MockAtIo::with_delay(128, Duration::from_millis(100));
    let cache = Arc::new(Cache::new(test_config(32), right.clone()).unwrap());

    let first_cache = Arc::clone(&cache);
    let first = thread::spawn(move || {
        let mut buffer = vec![0u8; 16];
        first_cache.read_locked(3, &mut buffer).unwrap();
        buffer
    });

    thread::sleep(Duration::from_millis(20));

    let second_cache = Arc::clone(&cache);
    let second = thread::spawn(move || {
        let mut buffer = vec![0u8; 8];
        second_cache.read_locked(5, &mut buffer).unwrap();
        buffer
    });

    assert_eq!(first.join().unwrap(), expected_bytes(3, 16));
    assert_eq!(second.join().unwrap(), expected_bytes(5, 8));
    assert_eq!(
        right.take_calls(),
        vec![IoCall::Read {
            offset: 0,
            length: 32
        }]
    );
}

#[test]
fn concurrent_same_block_miss_loads_backend_once_with_gate() {
    let temp_dir = TestTempDir::with_prefix("cache-same-block-read-gate");
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightRead);
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    let first_cache = Arc::clone(&cache);
    let (first_tx, first_rx) = mpsc::channel();
    let first = thread::spawn(move || {
        let mut buffer = vec![0u8; 16];
        let result = first_cache.read_locked(3, &mut buffer).map(|_| buffer);
        first_tx.send(result).unwrap();
    });

    assert!(gate.wait_until_reached(HookPoint::BeforeRightRead, 1, Duration::from_secs(1)));

    let second_cache = Arc::clone(&cache);
    let (second_tx, second_rx) = mpsc::channel();
    let second = thread::spawn(move || {
        let mut buffer = vec![0u8; 8];
        let result = second_cache.read_locked(5, &mut buffer).map(|_| buffer);
        second_tx.send(result).unwrap();
    });

    assert!(first_rx.recv_timeout(Duration::from_millis(50)).is_err());
    assert!(second_rx.recv_timeout(Duration::from_millis(50)).is_err());
    assert!(right.calls_snapshot().is_empty());
    assert_eq!(gate.arrival_count(HookPoint::BeforeRightRead), 1);

    gate.release_one(HookPoint::BeforeRightRead);

    assert_eq!(
        first_rx
            .recv_timeout(Duration::from_secs(2))
            .unwrap()
            .unwrap(),
        expected_bytes(3, 16)
    );
    assert_eq!(
        second_rx
            .recv_timeout(Duration::from_secs(2))
            .unwrap()
            .unwrap(),
        expected_bytes(5, 8)
    );
    first.join().unwrap();
    second.join().unwrap();
    assert_eq!(
        right.take_calls(),
        vec![IoCall::Read {
            offset: 0,
            length: 32
        }]
    );
}

#[test]
fn concurrent_same_block_write_miss_loads_backend_once() {
    let right = MockAtIo::with_delay(128, Duration::from_millis(100));
    let cache = Arc::new(Cache::new(test_config(32), right.clone()).unwrap());

    let first_cache = Arc::clone(&cache);
    let first = thread::spawn(move || {
        first_cache.write_locked(3, &[200, 201, 202, 203]).unwrap();
    });

    thread::sleep(Duration::from_millis(20));

    let second_cache = Arc::clone(&cache);
    let second = thread::spawn(move || {
        second_cache.write_locked(10, &[150, 151, 152]).unwrap();
    });

    first.join().unwrap();
    second.join().unwrap();

    let mut buffer = [0u8; 16];
    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(
        &buffer[..],
        &[
            0, 1, 2, 200, 201, 202, 203, 7, 8, 9, 150, 151, 152, 13, 14, 15
        ]
    );
    assert_eq!(
        right.take_calls(),
        vec![IoCall::Read {
            offset: 0,
            length: 32
        }]
    );
}

#[test]
fn concurrent_same_block_write_miss_materializes_once_after_pre_write_merge_with_gate() {
    let temp_dir = TestTempDir::with_prefix("cache-same-block-write-gate");
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightRead);
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    let first_cache = Arc::clone(&cache);
    let (first_tx, first_rx) = mpsc::channel();
    let first = thread::spawn(move || {
        first_tx
            .send(first_cache.write_locked(3, &[200, 201, 202, 203]))
            .unwrap();
    });

    let second_cache = Arc::clone(&cache);
    let (second_tx, second_rx) = mpsc::channel();
    let second = thread::spawn(move || {
        second_tx
            .send(second_cache.write_locked(10, &[150, 151, 152]))
            .unwrap();
    });

    assert_eq!(
        first_rx.recv_timeout(Duration::from_secs(2)).unwrap(),
        Ok(())
    );
    assert_eq!(
        second_rx.recv_timeout(Duration::from_secs(2)).unwrap(),
        Ok(())
    );
    first.join().unwrap();
    second.join().unwrap();
    assert!(right.calls_snapshot().is_empty());

    let first_read_cache = Arc::clone(&cache);
    let (first_read_tx, first_read_rx) = mpsc::channel();
    let first_read = thread::spawn(move || {
        let mut buffer = [0u8; 16];
        let result = first_read_cache.read_locked(0, &mut buffer).map(|_| buffer);
        first_read_tx.send(result).unwrap();
    });

    assert!(gate.wait_until_reached(HookPoint::BeforeRightRead, 1, Duration::from_secs(1)));

    let second_read_cache = Arc::clone(&cache);
    let (second_read_tx, second_read_rx) = mpsc::channel();
    let second_read = thread::spawn(move || {
        let mut buffer = [0u8; 16];
        let result = second_read_cache
            .read_locked(0, &mut buffer)
            .map(|_| buffer);
        second_read_tx.send(result).unwrap();
    });

    assert!(
        first_read_rx
            .recv_timeout(Duration::from_millis(50))
            .is_err()
    );
    assert!(
        second_read_rx
            .recv_timeout(Duration::from_millis(50))
            .is_err()
    );
    assert!(right.calls_snapshot().is_empty());
    assert_eq!(gate.arrival_count(HookPoint::BeforeRightRead), 1);

    gate.release_one(HookPoint::BeforeRightRead);

    assert_eq!(
        first_read_rx
            .recv_timeout(Duration::from_secs(2))
            .unwrap()
            .unwrap(),
        [
            0, 1, 2, 200, 201, 202, 203, 7, 8, 9, 150, 151, 152, 13, 14, 15
        ]
    );
    assert_eq!(
        second_read_rx
            .recv_timeout(Duration::from_secs(2))
            .unwrap()
            .unwrap(),
        [
            0, 1, 2, 200, 201, 202, 203, 7, 8, 9, 150, 151, 152, 13, 14, 15
        ]
    );
    first_read.join().unwrap();
    second_read.join().unwrap();
    assert_eq!(
        right.take_calls(),
        vec![IoCall::Read {
            offset: 0,
            length: 32
        }]
    );
}

#[test]
fn write_locked_waits_for_read_load_without_second_backend_read() {
    let right = MockAtIo::with_delay(128, Duration::from_millis(100));
    let cache = Arc::new(Cache::new(test_config(32), right.clone()).unwrap());

    let first_cache = Arc::clone(&cache);
    let first = thread::spawn(move || {
        let mut buffer = vec![0u8; 8];
        first_cache.read_locked(2, &mut buffer).unwrap();
        buffer
    });

    thread::sleep(Duration::from_millis(20));

    let second_cache = Arc::clone(&cache);
    let second = thread::spawn(move || {
        second_cache.write_locked(6, &[222, 223, 224]).unwrap();
    });

    assert_eq!(first.join().unwrap(), expected_bytes(2, 8));
    second.join().unwrap();

    let mut buffer = [0u8; 12];
    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer[..], &[0, 1, 2, 3, 4, 5, 222, 223, 224, 9, 10, 11]);
    assert_eq!(
        right.take_calls(),
        vec![IoCall::Read {
            offset: 0,
            length: 32
        }]
    );
}

#[test]
fn write_locked_waits_for_read_load_without_second_backend_read_with_gate() {
    let temp_dir = TestTempDir::with_prefix("cache-read-write-gate");
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightRead);
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    let first_cache = Arc::clone(&cache);
    let (first_tx, first_rx) = mpsc::channel();
    let first = thread::spawn(move || {
        let mut buffer = vec![0u8; 8];
        let result = first_cache.read_locked(2, &mut buffer).map(|_| buffer);
        first_tx.send(result).unwrap();
    });

    assert!(gate.wait_until_reached(HookPoint::BeforeRightRead, 1, Duration::from_secs(1)));

    let second_cache = Arc::clone(&cache);
    let (second_tx, second_rx) = mpsc::channel();
    let second = thread::spawn(move || {
        second_tx
            .send(second_cache.write_locked(6, &[222, 223, 224]))
            .unwrap();
    });

    assert!(first_rx.recv_timeout(Duration::from_millis(50)).is_err());
    assert!(second_rx.recv_timeout(Duration::from_millis(50)).is_err());
    assert!(right.calls_snapshot().is_empty());
    assert_eq!(gate.arrival_count(HookPoint::BeforeRightRead), 1);

    gate.release_one(HookPoint::BeforeRightRead);

    assert_eq!(
        first_rx
            .recv_timeout(Duration::from_secs(2))
            .unwrap()
            .unwrap(),
        expected_bytes(2, 8)
    );
    assert_eq!(
        second_rx.recv_timeout(Duration::from_secs(2)).unwrap(),
        Ok(())
    );
    first.join().unwrap();
    second.join().unwrap();

    let mut buffer = [0u8; 12];
    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer[..], &[0, 1, 2, 3, 4, 5, 222, 223, 224, 9, 10, 11]);
    assert_eq!(
        right.take_calls(),
        vec![IoCall::Read {
            offset: 0,
            length: 32
        }]
    );
}
