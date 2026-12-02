use super::*;
use crate::NetworkCacheDefaults;

#[test]
fn new_rejects_zero_block_size() {
    let error = Cache::new(test_config(0), MemoryAtIo::from_bytes(1, vec![0; 8])).unwrap_err();
    assert_eq!(
        error,
        CacheError::InvalidConfig("block_size_bytes must be greater than 0")
    );
}

#[test]
fn new_rejects_zero_fifo_capacity() {
    let mut config = test_config(8);
    config.fifo_capacity_blocks = 0;
    let error = Cache::new(config, MemoryAtIo::from_bytes(8, vec![0; 8])).unwrap_err();
    assert_eq!(
        error,
        CacheError::InvalidConfig("fifo_capacity_blocks must be greater than 0")
    );
}

#[test]
fn new_rejects_zero_lru_capacity() {
    let mut config = test_config(8);
    config.lru_capacity_blocks = 0;
    let error = Cache::new(config, MemoryAtIo::from_bytes(8, vec![0; 8])).unwrap_err();
    assert_eq!(
        error,
        CacheError::InvalidConfig("lru_capacity_blocks must be greater than 0")
    );
}

#[test]
fn new_rejects_zero_flush_parallelism() {
    let mut config = test_config(8);
    config.flush_io_parallelism = 0;
    let error = Cache::new(config, MemoryAtIo::from_bytes(8, vec![0; 8])).unwrap_err();
    assert_eq!(
        error,
        CacheError::InvalidConfig("flush_io_parallelism must be greater than 0")
    );
}

#[test]
fn new_rejects_zero_flush_pending_limit() {
    let mut config = test_config(8);
    config.flush_pending_limit_bytes = 0;
    let error = Cache::new(config, MemoryAtIo::from_bytes(8, vec![0; 8])).unwrap_err();
    assert_eq!(
        error,
        CacheError::InvalidConfig("flush_pending_limit_bytes must be greater than 0")
    );
}

#[test]
fn new_rejects_zero_flush_batch_max() {
    let mut config = test_config(8);
    config.flush_batch_max_bytes = 0;
    let error = Cache::new(config, MemoryAtIo::from_bytes(8, vec![0; 8])).unwrap_err();
    assert_eq!(
        error,
        CacheError::InvalidConfig("flush_batch_max_bytes must be greater than 0")
    );
}

#[test]
fn new_clamps_dirty_scan_interval_to_minimum_100ms() {
    let mut config = test_config(8);
    config.dirty_scan_interval = Duration::from_millis(20);
    let cache = Cache::new(config, MemoryAtIo::from_bytes(8, vec![0; 8])).unwrap();
    assert_eq!(
        cache.config().dirty_scan_interval,
        Duration::from_millis(100)
    );
}

#[test]
fn network_defaults_use_4k_blocks_and_scaled_capacities() {
    let defaults = NetworkCacheDefaults::default();
    assert_eq!(defaults.block_size_bytes, 4 * 1024);
    assert_eq!(defaults.fifo_capacity_blocks, 1536 * 8);
    assert_eq!(defaults.lru_capacity_blocks, 768 * 8);
    assert_eq!(defaults.flush_merge_ttl, Duration::from_secs(3));
    assert_eq!(defaults.flush_pending_limit_bytes, 64 * 1024 * 1024);
    assert_eq!(defaults.flush_batch_max_bytes, 4 * 1024 * 1024);
    assert_eq!(defaults.readahead_bytes, 32 * 1024);
    assert_eq!(defaults.large_read_bypass_bytes, 64 * 1024);
    assert_eq!(defaults.large_write_bypass_bytes, 64 * 1024);
}

#[test]
fn readahead_is_clamped_to_block_size_and_upper_bound() {
    let mut config = test_config(4096);
    config.readahead_bytes = 1024;
    let cache = Cache::new(config, MemoryAtIo::from_bytes(4096, vec![0; 8192])).unwrap();
    assert_eq!(cache.config().readahead_bytes, 4096);

    let mut config = test_config(4096);
    config.readahead_bytes = 1024 * 1024;
    let cache = Cache::new(config, MemoryAtIo::from_bytes(4096, vec![0; 8192])).unwrap();
    assert_eq!(cache.config().readahead_bytes, crate::MAX_READAHEAD_BYTES);
}

#[test]
fn zero_length_io_does_not_touch_backend() {
    let (cache, right) = cache_with(8, 64);
    cache.read_locked(0, &mut []).unwrap();
    cache.write_locked(0, &[]).unwrap();
    assert!(right.take_log().is_empty());
}

#[test]
fn activity_snapshot_tracks_flush_dirty_data() {
    let (cache, _right) = cache_with(8, 64);
    cache.write_locked(2, &[200, 201]).unwrap();

    let snapshot = cache.activity_snapshot();
    assert_eq!(snapshot.dirty_block_count, 1);
    assert!(snapshot.is_busy());
}

#[test]
fn debug_snapshot_reports_flush_pending_state() {
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new_for_test(held_config(8), right, TestHooks::disabled()).unwrap();

    cache.write_locked(2, &[200, 201]).unwrap();

    let snapshot = cache.debug_snapshot();
    assert!(snapshot.resident.blocks.is_empty());
    assert_eq!(snapshot.flush_ranges.len(), 1);
    let range = &snapshot.flush_ranges[0];
    assert_eq!(range.start, 2);
    assert_eq!(range.len, 2);
    // 部分写走 Hold：due_at 在 TTL 之后，不会立刻派发。
    assert!(range.due > range.first_seen);
}
