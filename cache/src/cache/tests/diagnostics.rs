use super::Cache;
use super::MockAtIo;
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
