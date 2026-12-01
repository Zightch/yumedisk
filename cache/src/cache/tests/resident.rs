use super::*;
use crate::test_support::QueueKindSnapshot;

#[test]
fn first_hit_promotes_fifo_block_into_lru() {
    let (cache, _right) = cache_with(8, 64);
    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    let before = cache.debug_snapshot();
    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    let after = cache.debug_snapshot();

    assert_eq!(before.resident.fifo_order, vec![0]);
    assert!(before.resident.lru_order.is_empty());
    assert!(after.resident.fifo_order.is_empty());
    assert_eq!(after.resident.lru_order, vec![0]);
    assert_eq!(after.resident.blocks[0].queue, QueueKindSnapshot::Lru);
}

#[test]
fn lru_hit_moves_block_to_tail() {
    let (cache, _right) = cache_with(8, 64);
    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    cache.read_locked(8, &mut [0u8; 1]).unwrap();
    cache.read_locked(8, &mut [0u8; 1]).unwrap();
    let before = cache.debug_snapshot();
    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    let after = cache.debug_snapshot();

    assert_eq!(before.resident.lru_order, vec![0, 1]);
    assert_eq!(after.resident.lru_order, vec![1, 0]);
}

#[test]
fn insert_evicts_clean_fifo_head() {
    let mut config = test_config(8);
    config.fifo_capacity_blocks = 1;
    config.lru_capacity_blocks = 1;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right).unwrap();

    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    cache.read_locked(8, &mut [0u8; 1]).unwrap();
    cache.read_locked(16, &mut [0u8; 1]).unwrap();

    let snapshot = cache.debug_snapshot();
    assert_eq!(snapshot.resident.fifo_order, vec![2]);
    assert_eq!(snapshot.resident.lru_order, vec![0]);
}

#[test]
fn dirty_fifo_victim_is_flushed_before_eviction() {
    let mut config = test_config(8);
    config.fifo_capacity_blocks = 1;
    config.lru_capacity_blocks = 1;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    cache.read_locked(8, &mut [0u8; 1]).unwrap();
    cache.patch_resident_for_test(1, 0..2, &[200, 201]).unwrap();
    cache.read_locked(16, &mut [0u8; 1]).unwrap();

    let snapshot = cache.debug_snapshot();
    let blocks = snapshot
        .resident
        .blocks
        .iter()
        .map(|block| block.block_index)
        .collect::<Vec<_>>();
    assert!(!blocks.contains(&1), "snapshot: {snapshot:?}");
    assert!(blocks.contains(&2));

    cache.flush_and_wait(Duration::from_secs(1)).unwrap();
    assert_eq!(write_calls(&right.take_log()), vec![(8, 2)]);
}

#[test]
fn sequential_read_triggers_readahead_window() {
    let mut config = test_config(8);
    config.readahead_bytes = 32;
    config.fifo_capacity_blocks = 16;
    let right = MemoryAtIo::from_bytes(8, test_bytes(256));
    let cache = Cache::new(config, right.clone()).unwrap();

    // 前两次连续读都只要当前块
    cache.read_locked(0, &mut [0u8; 8]).unwrap();
    cache.read_locked(8, &mut [0u8; 8]).unwrap();
    assert_eq!(read_calls(&right.take_log()), vec![(0, 8), (8, 8)]);

    // 第三次连续才开始翻倍
    cache.read_locked(16, &mut [0u8; 8]).unwrap();
    assert_eq!(read_calls(&right.take_log()), vec![(16, 16)]);

    // 窗口内部的读命中，不打断链条
    let mut buffer = [0u8; 8];
    cache.read_locked(24, &mut buffer).unwrap();
    assert_eq!(&buffer, &test_bytes(256)[24..32]);
    assert!(right.take_log().is_empty(), "readahead blocks should hit");

    // 接在 16..32 末尾：翻倍到配置上限
    cache.read_locked(32, &mut [0u8; 8]).unwrap();
    assert_eq!(read_calls(&right.take_log()), vec![(32, 32)]);

    // 上限封顶
    cache.read_locked(64, &mut [0u8; 8]).unwrap();
    assert_eq!(read_calls(&right.take_log()), vec![(64, 32)]);
}

#[test]
fn non_sequential_read_does_not_read_ahead() {
    let mut config = test_config(8);
    config.readahead_bytes = 32;
    let right = MemoryAtIo::from_bytes(8, test_bytes(128));
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.read_locked(0, &mut [0u8; 8]).unwrap();
    cache.read_locked(16, &mut [0u8; 8]).unwrap();

    assert_eq!(read_calls(&right.take_log()), vec![(0, 8), (16, 8)]);
}

#[test]
fn strided_reads_do_not_trigger_readahead() {
    let mut config = test_config(8);
    config.readahead_bytes = 32;
    let right = MemoryAtIo::from_bytes(8, test_bytes(128));
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.read_locked(0, &mut [0u8; 1]).unwrap();
    cache.read_locked(32, &mut [0u8; 1]).unwrap();

    assert_eq!(read_calls(&right.take_log()), vec![(0, 8), (32, 8)]);
}

#[test]
fn readahead_does_not_cross_the_configured_upper_bound() {
    let mut config = test_config(4096);
    config.readahead_bytes = 1024 * 1024; // 归一化到 64 KiB
    config.fifo_capacity_blocks = 64;
    let right = MemoryAtIo::from_bytes(4096, test_bytes(512 * 1024));
    let cache = Cache::new(config, right.clone()).unwrap();

    // block, block, 2x, 4x, 8x, 16x(上限), 仍然上限
    let expected = [
        (0u64, 4096usize),
        (4096, 4096),
        (8192, 8192),
        (16384, 16384),
        (32768, 32768),
        (65536, 64 * 1024),
        (131072, 64 * 1024),
    ];
    for (offset, window) in expected {
        cache.read_locked(offset, &mut vec![0u8; 4096]).unwrap();
        assert_eq!(
            read_calls(&right.take_log()),
            vec![(offset, window)],
            "offset {offset}"
        );
    }
}

#[test]
fn readahead_ramp_resets_when_the_run_breaks() {
    let mut config = test_config(4096);
    config.readahead_bytes = 32 * 1024;
    config.fifo_capacity_blocks = 64;
    let right = MemoryAtIo::from_bytes(4096, test_bytes(256 * 1024));
    let cache = Cache::new(config, right.clone()).unwrap();

    // 冷读一块：窗口从当前块起步
    cache.read_locked(0, &mut [0u8; 4096]).unwrap();
    assert_eq!(read_calls(&right.take_log()), vec![(0, 4096)]);

    // 跳读，不接在窗口末尾：爬坡清零，仍然只取一块
    cache.read_locked(64 * 1024, &mut [0u8; 4096]).unwrap();
    assert_eq!(read_calls(&right.take_log()), vec![(64 * 1024, 4096)]);

    // 紧接着读：仍是第二次，还是一块
    cache.read_locked(64 * 1024 + 4096, &mut [0u8; 4096]).unwrap();
    assert_eq!(
        read_calls(&right.take_log()),
        vec![(64 * 1024 + 4096, 4096)]
    );

    // 第三次连续：翻倍
    cache.read_locked(64 * 1024 + 8192, &mut [0u8; 4096]).unwrap();
    assert_eq!(
        read_calls(&right.take_log()),
        vec![(64 * 1024 + 8192, 8192)]
    );
}
