use super::*;

#[test]
fn first_cache_hit_promotes_fifo_block_into_lru() {
    let temp_dir = TestTempDir::with_prefix("cache-promote-fifo");
    let right = MockAtIo::with_len(128);
    let mut config = test_config(32);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new_for_test(config, right, TestHooks::default()).unwrap();

    cache.read_locked(0, &mut [0u8; 8]).unwrap();
    let before_hit = cache.debug_snapshot();
    cache.read_locked(0, &mut [0u8; 8]).unwrap();
    let after_hit = cache.debug_snapshot();

    assert_eq!(before_hit.resident.fifo_order, vec![0]);
    assert!(before_hit.resident.lru_order.is_empty());
    assert!(after_hit.resident.fifo_order.is_empty());
    assert_eq!(after_hit.resident.lru_order, vec![0]);
    assert_eq!(after_hit.resident.blocks[0].queue, QueueKindSnapshot::Lru);
}

#[test]
fn lru_hit_moves_block_to_tail_in_cache_flow() {
    let temp_dir = TestTempDir::with_prefix("cache-lru-tail");
    let right = MockAtIo::with_len(192);
    let mut config = test_config(32);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new_for_test(config, right, TestHooks::default()).unwrap();

    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    cache.read_locked(32, &mut [0u8; 1]).unwrap();
    cache.read_locked(32, &mut [0u8; 1]).unwrap();
    let before_refresh = cache.debug_snapshot();
    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    let after_refresh = cache.debug_snapshot();

    assert_eq!(before_refresh.resident.lru_order, vec![0, 1]);
    assert_eq!(after_refresh.resident.lru_order, vec![1, 0]);
}

#[test]
fn insert_evicts_fifo_head_before_lru_resident() {
    let temp_dir = TestTempDir::with_prefix("cache-fifo-victim");
    let right = MockAtIo::with_len(192);
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 1;
    config.lru_capacity_blocks = 1;
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new_for_test(config, right.clone(), TestHooks::default()).unwrap();

    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    cache.read_locked(32, &mut [0u8; 1]).unwrap();
    cache.read_locked(64, &mut [0u8; 1]).unwrap();
    let snapshot = cache.debug_snapshot();
    right.take_calls();

    assert_eq!(snapshot.resident.fifo_order, vec![2]);
    assert_eq!(snapshot.resident.lru_order, vec![0]);
    assert_eq!(
        snapshot
            .resident
            .blocks
            .iter()
            .map(|block| block.block_index)
            .collect::<Vec<_>>(),
        vec![0, 2]
    );

    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    assert!(right.take_calls().is_empty());
}

#[test]
fn temp_file_limit_two_allows_second_snapshot_then_stops() {
    let temp_dir = TestTempDir::with_prefix("cache-temp-limit-two");
    let right = MockAtIo::with_len(192);
    let mut config = test_config(32);
    config.fifo_capacity_blocks = 1;
    config.lru_capacity_blocks = 1;
    config.temp_slots = 2;
    config.dirty_scan_interval = Duration::from_secs(60);
    config.temp_dir = temp_dir.path().to_path_buf();
    let cache = Cache::new(config, right).unwrap();

    cache.write_locked(4, &[200, 201, 202]).unwrap();
    cache.read_locked(32, &mut [0u8; 1]).unwrap();
    cache.write_locked(36, &[210, 211]).unwrap();

    let mut state = cache.state.lock().unwrap();
    let created = Cache::<MockAtIo>::create_snapshot_temp_locked(
        cache.config(),
        &mut state,
        cache.temp_store(),
    )
    .unwrap();
    assert!(created);
    assert_eq!(state.temp_catalog.spilled_dirty.len(), 0);
    assert!(state.temp_catalog.resident_temp.contains_key(&1));
    assert_eq!(state.temp_live_count(), 1);
    assert!(state.pre_write.lookup(0).is_some());

    let created_again = Cache::<MockAtIo>::create_snapshot_temp_locked(
        cache.config(),
        &mut state,
        cache.temp_store(),
    )
    .unwrap();
    let temp_live_count = state.temp_live_count();
    drop(state);

    assert!(!created_again);
    assert_eq!(temp_live_count, 1);
}
