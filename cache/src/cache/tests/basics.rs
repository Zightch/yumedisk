use super::*;

#[test]
fn new_rejects_zero_block_size() {
    let error = Cache::new(test_config(0), MockAtIo::default()).unwrap_err();
    assert_eq!(
        error,
        CacheError::InvalidConfig("block_size_bytes must be greater than 0")
    );
}

#[test]
fn new_rejects_zero_fifo_capacity() {
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 0;

    let error = Cache::new(config, MockAtIo::default()).unwrap_err();
    assert_eq!(
        error,
        CacheError::InvalidConfig("fifo_capacity_blocks must be greater than 0")
    );
}

#[test]
fn new_rejects_zero_lru_capacity() {
    let mut config = test_config(32);
    config.lru_capacity_blocks = 0;

    let error = Cache::new(config, MockAtIo::default()).unwrap_err();
    assert_eq!(
        error,
        CacheError::InvalidConfig("lru_capacity_blocks must be greater than 0")
    );
}

#[test]
fn new_rejects_zero_temp_slot_limit() {
    let mut config = test_config(32);
    config.temp_slots = 0;

    let error = Cache::new(config, MockAtIo::default()).unwrap_err();
    assert_eq!(
        error,
        CacheError::InvalidConfig("temp_slots must be greater than 0")
    );
}

#[test]
fn new_clamps_dirty_scan_interval_to_minimum_100ms() {
    let mut config = test_config(32);
    config.dirty_scan_interval = Duration::from_millis(20);

    let cache = Cache::new(config, MockAtIo::default()).unwrap();

    assert_eq!(
        cache.config().dirty_scan_interval,
        Duration::from_millis(100)
    );
}

#[test]
fn new_rejects_zero_temp_io_parallelism() {
    let mut config = test_config(32);
    config.temp_io_parallelism = 0;

    let error = Cache::new(config, MockAtIo::default()).unwrap_err();
    assert_eq!(
        error,
        CacheError::InvalidConfig("temp_io_parallelism must be greater than 0")
    );
}

#[test]
fn read_right_block_rejects_misaligned_offset() {
    let cache = Cache::new(test_config(32), MockAtIo::default()).unwrap();
    let mut buffer = [0u8; 32];
    let error = cache.read_right_block(1, &mut buffer).unwrap_err();
    assert_eq!(
        error,
        CacheError::MisalignedRightIo {
            offset: 1,
            length: 32,
            block_size: 32,
        }
    );
}

#[test]
fn read_right_block_rejects_wrong_length() {
    let cache = Cache::new(test_config(32), MockAtIo::default()).unwrap();
    let mut buffer = [0u8; 16];
    let error = cache.read_right_block(32, &mut buffer).unwrap_err();
    assert_eq!(
        error,
        CacheError::MisalignedRightIo {
            offset: 32,
            length: 16,
            block_size: 32,
        }
    );
}

#[test]
fn aligned_right_io_reaches_backend_once() {
    let right = MockAtIo::with_len(160);
    let cache = Cache::new(test_config(32), right.clone()).unwrap();
    let mut read_buffer = [0u8; 32];
    let write_buffer = [7u8; 32];

    cache.read_right_block(64, &mut read_buffer).unwrap();
    cache.write_right_block(96, &write_buffer).unwrap();

    assert_eq!(read_buffer[0], 64);
    assert_eq!(read_buffer[31], 95);
    assert_eq!(
        right.take_calls(),
        vec![
            IoCall::Read {
                offset: 64,
                length: 32
            },
            IoCall::Write {
                offset: 96,
                length: 32
            }
        ]
    );
}

#[test]
fn debug_snapshot_reports_resident_state_for_test_build() {
    let temp_dir = TestTempDir::new();
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new_for_test(config, right, TestHooks::default()).unwrap();

    cache.write_locked(4, &[200, 201]).unwrap();

    let snapshot = cache.debug_snapshot();
    assert!(snapshot.resident.fifo_order.is_empty());
    assert!(snapshot.resident.lru_order.is_empty());
    assert_eq!(snapshot.pre_write.len(), 1);
    assert!(snapshot.spilled_dirty.is_empty());
    assert!(snapshot.active_temp_ops.is_empty());
    assert!(snapshot.active_temp_blocks.is_empty());
    assert_eq!(snapshot.foreground_dirty_eviction_waiters, 0);
    assert!(!snapshot.stop_requested);
    let pre_write = snapshot
        .pre_write
        .iter()
        .find(|block| block.block_index == 0)
        .unwrap();
    assert_eq!(pre_write.valid_len, 32);
    assert!(!pre_write.is_full_block);
    assert!(!pre_write.has_reservation);
}

#[test]
fn activity_snapshot_reports_dirty_resident_block() {
    let temp_dir = TestTempDir::with_prefix("cache-activity-dirty");
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right).unwrap();

    cache.write_locked(4, &[200, 201]).unwrap();

    let snapshot = cache.activity_snapshot();
    assert_eq!(snapshot.dirty_block_count, 1);
    assert_eq!(snapshot.active_temp_op_count, 0);
    assert_eq!(snapshot.pre_write_count, 1);
    assert!(snapshot.is_busy());
}

#[test]
fn activity_snapshot_counts_temp_backed_dirty_data_and_active_temp_ops() {
    let temp_dir = TestTempDir::with_prefix("cache-activity-temp");
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right).unwrap();

    {
        let mut state = cache.state.lock().unwrap();
        state.temp_catalog.spilled_dirty.insert(
            3,
            SpilledDirty {
                valid_len: 32,
                lifecycle: TempLifecycle::Alive,
                reader_count: 0,
            },
        );
        state.temp_catalog.resident_temp.insert(
            4,
            ResidentTemp {
                lifecycle: TempLifecycle::Alive,
            },
        );
        state.temp_catalog.active_temp_ops.insert(
            5,
            ActiveTempOp {
                kind: TempOpKind::Flush,
                claims_new_live_slot: false,
            },
        );
    }

    let snapshot = cache.activity_snapshot();
    assert_eq!(snapshot.dirty_block_count, 2);
    assert_eq!(snapshot.active_temp_op_count, 1);
    assert_eq!(snapshot.pre_write_count, 0);
    assert!(snapshot.is_busy());
}

#[test]
fn activity_snapshot_is_not_busy_for_temp_ops_without_dirty_data() {
    let temp_dir = TestTempDir::with_prefix("cache-activity-temp-only");
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right).unwrap();

    {
        let mut state = cache.state.lock().unwrap();
        state.temp_catalog.active_temp_ops.insert(
            5,
            ActiveTempOp {
                kind: TempOpKind::Flush,
                claims_new_live_slot: false,
            },
        );
    }

    let snapshot = cache.activity_snapshot();
    assert_eq!(snapshot.dirty_block_count, 0);
    assert_eq!(snapshot.active_temp_op_count, 1);
    assert!(!snapshot.is_busy());
}

#[test]
fn activity_snapshot_is_idle_when_no_dirty_data_or_temp_ops_exist() {
    let temp_dir = TestTempDir::with_prefix("cache-activity-idle");
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right).unwrap();

    let snapshot = cache.activity_snapshot();
    assert_eq!(snapshot.dirty_block_count, 0);
    assert_eq!(snapshot.active_temp_op_count, 0);
    assert_eq!(snapshot.pre_write_count, 0);
    assert!(!snapshot.is_busy());
}

#[test]
fn activity_snapshot_deduplicates_resident_dirty_and_resident_temp() {
    let temp_dir = TestTempDir::with_prefix("cache-activity-dedup");
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.dirty_scan_interval = Duration::from_secs(60);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right).unwrap();

    {
        let mut state = cache.state.lock().unwrap();
        state
            .resident
            .insert_loading_placeholder(0, 32, LoadState::LoadingRemote)
            .unwrap();
        state.resident.finish_remote_load(0, vec![0u8; 32]).unwrap();
        state.resident.mark_dirty_ranges(0, &[0..4]).unwrap();
        state.temp_catalog.resident_temp.insert(
            0,
            ResidentTemp {
                lifecycle: TempLifecycle::Alive,
            },
        );
    }

    let snapshot = cache.activity_snapshot();
    assert_eq!(snapshot.dirty_block_count, 1);
    assert_eq!(snapshot.active_temp_op_count, 0);
    assert_eq!(snapshot.pre_write_count, 0);
    assert!(snapshot.is_busy());
}

#[test]
fn configured_block_size_controls_right_io_granularity() {
    let temp_dir = TestTempDir::with_prefix("cache-block-size");
    let right = MemoryAtIo::from_bytes(16, test_bytes(96));
    let mut config = test_config(16);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right.clone()).unwrap();
    let mut buffer = [0u8; 6];

    cache.write_locked(14, &[200, 201, 202, 203]).unwrap();
    cache.read_locked(12, &mut buffer).unwrap();

    assert_eq!(&buffer[..], &[12, 13, 200, 201, 202, 203]);
    let log = right.take_log();
    assert_eq!(log.len(), 2);
    assert_eq!(log[0].operation, IoOperation::Read);
    assert_eq!(log[0].offset, 0);
    assert_eq!(log[0].length, 16);
    assert_eq!(log[0].block_index, 0);
    assert_eq!(log[1].operation, IoOperation::Read);
    assert_eq!(log[1].offset, 16);
    assert_eq!(log[1].length, 16);
    assert_eq!(log[1].block_index, 1);
}
