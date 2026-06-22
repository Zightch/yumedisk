use super::*;

#[test]
fn right_read_failure_aborts_placeholder_and_allows_retry() {
    let temp_dir = TestTempDir::with_prefix("cache-right-read-fault");
    let failures = IoFailureController::new();
    failures.fail_once(IoOperation::Read, Some(0), CacheError::NotImplemented);
    let right = MemoryAtIo::with_failures(32, test_bytes(128), IoTimings::default(), failures);
    let mut config = test_config(32);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right.clone()).unwrap();

    let error = cache.read_locked(0, &mut [0u8; 8]).unwrap_err();
    assert_eq!(error, CacheError::NotImplemented);
    assert!(cache.state.lock().unwrap().resident.get(0).is_none());

    let mut buffer = [0u8; 8];
    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer[..], &[0, 1, 2, 3, 4, 5, 6, 7]);
    assert_eq!(
        right
            .take_log()
            .into_iter()
            .map(|entry| entry.result)
            .collect::<Vec<_>>(),
        vec![Err(CacheError::NotImplemented), Ok(())]
    );
}

#[test]
fn read_locked_hits_resident_after_first_miss() {
    let right = MockAtIo::with_len(128);
    let cache = Cache::new(test_config(32), right.clone()).unwrap();
    let mut first = [0u8; 7];
    let mut second = [0u8; 7];

    cache.read_locked(5, &mut first).unwrap();
    cache.read_locked(5, &mut second).unwrap();

    assert_eq!(&first[..], &expected_bytes(5, 7));
    assert_eq!(&second[..], &expected_bytes(5, 7));
    assert_eq!(
        right.take_calls(),
        vec![IoCall::Read {
            offset: 0,
            length: 32
        }]
    );
}

#[test]
fn read_locked_spans_multiple_blocks_with_aligned_backend_reads() {
    let right = MockAtIo::with_len(160);
    let cache = Cache::new(test_config(32), right.clone()).unwrap();
    let mut buffer = [0u8; 40];

    cache.read_locked(28, &mut buffer).unwrap();

    assert_eq!(&buffer[..], &expected_bytes(28, 40));
    assert_eq!(
        right.take_calls(),
        vec![
            IoCall::Read {
                offset: 0,
                length: 32
            },
            IoCall::Read {
                offset: 32,
                length: 32
            },
            IoCall::Read {
                offset: 64,
                length: 32
            }
        ]
    );
}

#[test]
fn read_locked_reads_tail_slice_from_single_loaded_block() {
    let right = MockAtIo::with_len(128);
    let cache = Cache::new(test_config(32), right.clone()).unwrap();
    let mut buffer = [0u8; 4];

    cache.read_locked(60, &mut buffer).unwrap();

    assert_eq!(&buffer[..], &expected_bytes(60, 4));
    assert_eq!(
        right.take_calls(),
        vec![IoCall::Read {
            offset: 32,
            length: 32
        }]
    );
}

#[test]
fn write_locked_patches_resident_hit_without_backend_write() {
    let right = MockAtIo::with_len(128);
    let cache = Cache::new(test_config(32), right.clone()).unwrap();
    let mut warm = [0u8; 1];
    let mut buffer = [0u8; 8];

    cache.read_locked(0, &mut warm).unwrap();
    cache.write_locked(4, &[200, 201, 202]).unwrap();
    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer[..], &[0, 1, 2, 3, 200, 201, 202, 7]);
    assert_eq!(
        right.take_calls(),
        vec![IoCall::Read {
            offset: 0,
            length: 32
        }]
    );
}

#[test]
fn write_locked_miss_reads_full_block_once_and_patches_resident() {
    let right = MockAtIo::with_len(128);
    let cache = Cache::new(test_config(32), right.clone()).unwrap();
    let mut buffer = [0u8; 10];

    cache.write_locked(5, &[90, 91, 92]).unwrap();
    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer[..], &[0, 1, 2, 3, 4, 90, 91, 92, 8, 9]);
    assert_eq!(
        right.take_calls(),
        vec![IoCall::Read {
            offset: 0,
            length: 32
        }]
    );
}

#[test]
fn sequential_half_block_writes_fill_pre_write_without_first_remote_read() {
    let temp_dir = TestTempDir::with_prefix("cache-prewrite-seq-half");
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right.clone()).unwrap();
    let first = vec![0xA1; 16];
    let second = vec![0xB2; 16];

    cache.write_locked(0, &first).unwrap();
    assert!(right.calls_snapshot().is_empty());
    {
        let state = cache.state.lock().unwrap();
        let lookup = state.pre_write.lookup(0).unwrap();
        assert!(!lookup.is_full_block);
    }

    cache.write_locked(16, &second).unwrap();
    wait_until(Duration::from_secs(1), || {
        cache
            .state
            .lock()
            .unwrap()
            .temp_catalog
            .spilled_dirty
            .contains_key(&0)
    });

    assert!(right.calls_snapshot().is_empty());
    {
        let state = cache.state.lock().unwrap();
        assert!(state.pre_write.lookup(0).is_none());
        assert_eq!(
            state.temp_catalog.spilled_dirty.get(&0),
            Some(&SpilledDirty {
                valid_len: 32,
                lifecycle: TempLifecycle::Alive,
                reader_count: 0,
            })
        );
    }
}

#[test]
fn write_locked_spans_multiple_blocks_without_backend_write() {
    let temp_dir = TestTempDir::with_prefix("cache-write-span-prewrite");
    let right = MockAtIo::with_len(160);
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 4;
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right.clone()).unwrap();
    let patch = vec![0xAB; 40];
    let mut buffer = [0u8; 40];

    cache.write_locked(28, &patch).unwrap();
    cache.read_locked(28, &mut buffer).unwrap();

    assert_eq!(&buffer[..], &patch[..]);
    let calls = right.take_calls();
    assert!(calls.contains(&IoCall::Read {
        offset: 0,
        length: 32
    }));
    assert!(calls.contains(&IoCall::Read {
        offset: 64,
        length: 32
    }));
    assert_eq!(
        calls
            .iter()
            .filter(|call| matches!(call, IoCall::Read { .. }))
            .count(),
        2
    );
}
