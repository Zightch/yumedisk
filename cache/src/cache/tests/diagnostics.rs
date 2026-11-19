use std::time::Duration;

use super::Cache;
use super::MockAtIo;
use super::TestTempDir;
use super::test_config;

#[test]
fn diagnostic_handle_is_bounded_and_marks_state_lock_contention() {
    let cache =
        Cache::new(test_config(64), MockAtIo::with_len(256)).expect("test cache should build");
    let handle = cache.diagnostic_handle();

    let initial = handle.try_snapshot();
    assert!(initial.cache_alive);
    assert!(initial.state_available);
    assert!(initial.job_queues_available);
    assert!(initial.heavy_io_available);

    let state_guard = cache
        .state
        .lock()
        .expect("cache state should not be poisoned");
    let contended = handle.try_snapshot();
    assert!(contended.cache_alive);
    assert!(!contended.state_available);
    assert!(contended.job_queues_available);
    assert!(contended.heavy_io_available);
    drop(state_guard);

    drop(cache);
    let closed = handle.try_snapshot();
    assert!(!closed.cache_alive);
    assert!(!closed.job_queues_available);
    assert!(!closed.heavy_io_available);
}

#[test]
fn diagnostic_snapshot_reports_current_activity_values() {
    let temp_dir = TestTempDir::with_prefix("cache-diagnostics-values");
    let mut config = test_config(64);
    config.dirty_scan_interval = Duration::from_secs(60);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, MockAtIo::with_len(256)).unwrap();
    let handle = cache.diagnostic_handle();

    cache.write_locked(4, &[200, 201, 202]).unwrap();

    let snapshot = handle.try_snapshot();
    assert!(snapshot.cache_alive);
    assert!(snapshot.state_available);
    assert_eq!(snapshot.dirty_block_count, 1);
    assert_eq!(snapshot.active_temp_op_count, 0);
    assert_eq!(snapshot.pre_write_count, 1);
    assert_eq!(snapshot.temp_live_count, 0);
    assert_eq!(snapshot.temp_flush_in_flight_count, 0);
    assert_eq!(snapshot.foreground_dirty_eviction_waiters, 0);
    assert!(!snapshot.force_flush_requested);
    assert!(!snapshot.stop_requested);
    assert!(snapshot.job_queues_available);
    assert_eq!(snapshot.exec_queue_depth, 0);
    assert_eq!(snapshot.send_queue_depth, 0);
    assert!(snapshot.heavy_io_available);
    assert_eq!(snapshot.heavy_io_global_in_flight, 0);
    assert_eq!(snapshot.heavy_io_temp_local_in_flight, 0);
    assert_eq!(snapshot.heavy_io_right_in_flight, 0);
}
