use super::*;

#[test]
fn read_miss_loads_one_block_and_hit_reuses_it() {
    let (cache, right) = cache_with(8, 64);
    let mut first = [0u8; 4];
    let mut second = [0u8; 4];

    cache.read_locked(3, &mut first).unwrap();
    cache.read_locked(3, &mut second).unwrap();

    assert_eq!(&first, &[3, 4, 5, 6]);
    assert_eq!(&second, &[3, 4, 5, 6]);
    assert_eq!(read_calls(&right.take_log()), vec![(0, 8)]);
}

#[test]
fn read_spans_blocks_in_order() {
    let (cache, right) = cache_with(8, 64);
    let mut buffer = [0u8; 20];

    cache.read_locked(6, &mut buffer).unwrap();

    assert_eq!(&buffer, &test_bytes(64)[6..26]);
    assert_eq!(
        read_calls(&right.take_log()),
        vec![(0, 8), (8, 8), (16, 8), (24, 8)]
    );
}

#[test]
fn write_hit_patches_resident_block() {
    let (cache, right) = cache_with(8, 64);
    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    right.take_log();

    cache.write_locked(2, &[200, 201]).unwrap();
    let mut buffer = [0u8; 8];
    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer, &[0, 1, 200, 201, 4, 5, 6, 7]);
    assert!(right.take_log().is_empty());
}

#[test]
fn write_miss_enters_pre_write_without_remote_read() {
    let (cache, right) = cache_with(8, 64);

    cache.write_locked(2, &[200, 201]).unwrap();

    assert!(right.take_log().is_empty());
    let snapshot = cache.debug_snapshot();
    assert_eq!(snapshot.pre_write.len(), 1);
    assert!(snapshot.resident.blocks.is_empty());
}

#[test]
fn full_block_write_is_submitted_to_flush_without_read() {
    let (cache, right) = cache_with(8, 64);
    let data = vec![0xAB; 8];

    cache.write_locked(0, &data).unwrap();

    wait_until(Duration::from_secs(1), || {
        !write_calls(&right.log_snapshot()).is_empty()
    });
    assert_eq!(write_calls(&right.take_log()), vec![(0, 8)]);
    assert!(read_calls(&right.log_snapshot()).is_empty());
}

#[test]
fn cold_partial_write_flushes_only_the_written_bytes() {
    let mut config = test_config(8);
    config.dirty_scan_interval = Duration::from_millis(100);
    config.pre_write_ttl = Duration::from_millis(100);
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_locked(2, &[200, 201, 202]).unwrap();

    wait_until(Duration::from_secs(1), || {
        write_calls(&right.log_snapshot()).contains(&(2, 3))
    });
    assert!(read_calls(&right.log_snapshot()).is_empty());
    assert_eq!(cache.activity_snapshot().pre_write_count, 0);
}

#[test]
fn read_after_partial_write_materializes_the_block() {
    let (cache, right) = cache_with(8, 64);
    cache.write_locked(2, &[200, 201, 202]).unwrap();
    let mut buffer = [0u8; 8];

    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer, &[0, 1, 200, 201, 202, 5, 6, 7]);
    assert_eq!(read_calls(&right.take_log()), vec![(0, 8)]);
}

#[test]
fn pre_write_capacity_pressure_drains_the_oldest_entry() {
    let mut config = test_config(8);
    config.pre_write_slots = 1;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_locked(0, &[10, 11]).unwrap();
    cache.write_locked(8, &[20, 21]).unwrap();

    wait_until(Duration::from_secs(1), || {
        write_calls(&right.log_snapshot()).contains(&(0, 2))
    });
    let snapshot = cache.debug_snapshot();
    assert_eq!(snapshot.pre_write.len(), 1);
    assert_eq!(snapshot.pre_write[0].block_index, 1);
}

#[test]
fn large_read_bypass_goes_direct_without_touching_resident() {
    let mut config = test_config(8);
    config.large_read_bypass_bytes = 16;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();
    let mut buffer = [0u8; 16];

    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer, &test_bytes(64)[0..16]);
    assert_eq!(read_calls(&right.take_log()), vec![(0, 16)]);
    assert!(cache.debug_snapshot().resident.blocks.is_empty());
}

#[test]
fn large_read_bypass_falls_back_when_pre_write_covers_the_range() {
    let mut config = test_config(8);
    config.large_read_bypass_bytes = 16;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();
    cache.write_locked(2, &[200, 201]).unwrap();
    let mut buffer = [0u8; 16];

    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer[..8], &[0, 1, 200, 201, 4, 5, 6, 7]);
    assert!(read_calls(&right.log_snapshot()).contains(&(0, 8)));
    assert!(
        cache
            .debug_snapshot()
            .resident
            .blocks
            .iter()
            .any(|block| block.block_index == 0)
    );
}

#[test]
fn large_write_bypass_submits_to_flush_without_pre_write() {
    let mut config = test_config(8);
    config.large_write_bypass_bytes = 8;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_locked(0, &[7u8; 8]).unwrap();

    let snapshot = cache.debug_snapshot();
    assert!(snapshot.pre_write.is_empty());
    assert!(snapshot.resident.blocks.is_empty());
    assert!(!snapshot.flush_ranges.is_empty());

    cache.flush_and_wait(Duration::from_secs(1)).unwrap();
    assert_eq!(write_calls(&right.take_log()), vec![(0, 8)]);
}

#[test]
fn large_write_bypass_falls_back_when_resident_covers_the_range() {
    let mut config = test_config(8);
    config.large_write_bypass_bytes = 8;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();
    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    right.take_log();

    cache.write_locked(0, &[7u8; 8]).unwrap();

    let snapshot = cache.debug_snapshot();
    assert!(snapshot.pre_write.is_empty());
    assert_eq!(snapshot.resident.blocks.len(), 1);
    assert_eq!(snapshot.resident.blocks[0].dirty_ranges, vec![0..8]);
}

#[test]
fn read_serves_flush_inflight_data_without_remote_read() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let mut config = test_config(8);
    config.large_write_bypass_bytes = 16;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache =
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap();

    cache.write_locked(0, &[9u8; 16]).unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(1)));

    let mut buffer = [0u8; 16];
    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer, &[9u8; 16]);
    assert!(read_calls(&right.log_snapshot()).is_empty());

    gate.open(HookPoint::BeforeRightWrite);
    gate.release_all_current(HookPoint::BeforeRightWrite);
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();
}

#[test]
fn partial_flush_coverage_reads_only_the_remote_gaps() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let mut config = test_config(8);
    config.large_write_bypass_bytes = 8;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache =
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap();

    cache.write_locked(4, &[5u8; 8]).unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(1)));

    let mut buffer = [0u8; 8];
    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer[..4], &[0, 1, 2, 3]);
    assert_eq!(&buffer[4..], &[5u8; 4]);
    assert_eq!(read_calls(&right.log_snapshot()), vec![(0, 4)]);

    gate.open(HookPoint::BeforeRightWrite);
    gate.release_all_current(HookPoint::BeforeRightWrite);
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();
}

#[test]
fn read_after_flush_ack_reads_remote() {
    let mut config = test_config(8);
    config.large_write_bypass_bytes = 8;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_locked(0, &[42u8; 8]).unwrap();
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();
    right.take_log();

    let mut buffer = [0u8; 8];
    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer, &[42u8; 8]);
    assert_eq!(read_calls(&right.take_log()), vec![(0, 8)]);
}

#[test]
fn write_to_flush_covered_block_installs_latest_block_before_patch() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let mut config = test_config(8);
    config.large_write_bypass_bytes = 8;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache =
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap();

    cache.write_locked(0, &[9u8; 8]).unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(1)));

    cache.write_locked(2, &[7u8, 7]).unwrap();
    let mut buffer = [0u8; 8];
    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer, &[9, 9, 7, 7, 9, 9, 9, 9]);
    assert!(read_calls(&right.log_snapshot()).is_empty());

    gate.open(HookPoint::BeforeRightWrite);
    gate.release_all_current(HookPoint::BeforeRightWrite);
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    assert_eq!(right.storage_slice(0, 8), vec![9, 9, 7, 7, 9, 9, 9, 9]);
}

#[test]
fn partial_flush_coverage_is_not_shadowed_by_a_block_load() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let mut config = test_config(8);
    config.large_write_bypass_bytes = 4;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache =
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap();

    cache.write_locked(4, &[9u8; 4]).unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(1)));

    let mut first = [0u8; 1];
    cache.read_locked(0, &mut first).unwrap();
    let mut tail = [0u8; 4];
    cache.read_locked(4, &mut tail).unwrap();

    let calls = read_calls(&right.log_snapshot());
    gate.open(HookPoint::BeforeRightWrite);
    gate.release_all_current(HookPoint::BeforeRightWrite);
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    assert_eq!(first[0], 0);
    assert_eq!(&tail, &[9u8; 4]);
    // 每次 LoadFlush 都会补块内缺口 0..4；4..8 始终来自 flush，不读远端。
    assert_eq!(calls, vec![(0, 4), (0, 4)]);
}
