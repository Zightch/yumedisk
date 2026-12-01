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
    // 跨块读整段下发：一次块对齐的读，而不是每块一次。
    assert_eq!(read_calls(&right.take_log()), vec![(0, 32)]);
}

fn span_config(block: u32, fifo: usize) -> CacheConfig {
    let mut config = test_config(block);
    config.fifo_capacity_blocks = fifo;
    config.lru_capacity_blocks = fifo;
    config.readahead_bytes = 0;
    config
}

#[test]
fn cold_multi_block_read_uses_one_remote_request() {
    let block = 4096u32;
    let total = 128 * 1024;
    let right = MemoryAtIo::from_bytes(block, test_bytes(total));
    let cache = Cache::new(span_config(block, 64), right.clone()).unwrap();
    let mut buffer = vec![0u8; total];

    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer[..], &test_bytes(total)[..]);
    assert_eq!(read_calls(&right.take_log()), vec![(0, total)]);
    assert_eq!(cache.debug_snapshot().resident.blocks.len(), 32);
}

#[test]
fn unaligned_multi_block_read_is_aligned_once() {
    let block = 4096u32;
    let total = 256 * 1024;
    let right = MemoryAtIo::from_bytes(block, test_bytes(total));
    let cache = Cache::new(span_config(block, 64), right.clone()).unwrap();
    let mut buffer = vec![0u8; 31_232];

    // 1024..32256，首尾都不在块边界上。
    cache.read_locked(1024, &mut buffer).unwrap();

    assert_eq!(&buffer[..], &test_bytes(total)[1024..32256]);
    assert_eq!(read_calls(&right.take_log()), vec![(0, 32_768)]);
}

#[test]
fn span_read_keeps_flush_bytes_authoritative() {
    let block = 4096u32;
    let total = 64 * 1024;
    let mut config = held_config(block);
    config.fifo_capacity_blocks = 64;
    config.lru_capacity_blocks = 64;
    config.readahead_bytes = 0;
    let right = MemoryAtIo::from_bytes(block, test_bytes(total));
    let cache = Cache::new(config, right.clone()).unwrap();

    // 冷写块 1，留在 flush pending 里。
    cache.write_locked(4096, &[0xAA, 0xBB, 0xCC, 0xDD]).unwrap();
    right.take_log();

    let mut buffer = vec![0u8; 32_768];
    cache.read_locked(0, &mut buffer).unwrap();

    // 中间被 flush 覆盖的块必须来自 flush，不是远端旧值。
    assert_eq!(&buffer[4096..4100], &[0xAA, 0xBB, 0xCC, 0xDD]);
    assert_eq!(&buffer[0..4], &test_bytes(total)[0..4]);
    // 缺失跨度仍然是一笔。
    assert_eq!(read_calls(&right.take_log()), vec![(0, 32_768)]);
}

#[test]
fn span_read_survives_full_fifo() {
    let block = 4096u32;
    let total = 64 * 1024;
    let right = MemoryAtIo::from_bytes(block, test_bytes(total));
    let cache = Cache::new(span_config(block, 2), right.clone()).unwrap();
    let mut buffer = vec![0u8; 32_768];

    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer[..], &test_bytes(total)[0..32_768]);
    assert_eq!(read_calls(&right.take_log()), vec![(0, 32_768)]);
}

#[test]
fn failed_span_read_can_be_retried() {
    let block = 4096u32;
    let total = 64 * 1024;
    let failures = IoFailureController::new();
    failures.fail_once(IoOperation::Read, Some(0), CacheError::NotImplemented);
    let right = MemoryAtIo::with_failures(
        block,
        test_bytes(total),
        crate::test_support::IoTimings::default(),
        failures,
    );
    let cache = Cache::new(span_config(block, 64), right.clone()).unwrap();
    let mut buffer = vec![0u8; 32_768];

    assert!(cache.read_locked(0, &mut buffer).is_err());

    cache.read_locked(0, &mut buffer).unwrap();
    assert_eq!(&buffer[..], &test_bytes(total)[0..32_768]);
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
fn write_miss_enters_flush_without_remote_read() {
    let (cache, right) = cache_with(8, 64);

    cache.write_locked(2, &[200, 201]).unwrap();

    assert!(right.take_log().is_empty());
    let snapshot = cache.debug_snapshot();
    assert_eq!(snapshot.flush_ranges.len(), 1);
    assert_eq!(snapshot.flush_ranges[0].start, 2);
    assert_eq!(snapshot.flush_ranges[0].len, 2);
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
    config.flush_merge_ttl = Duration::from_millis(100);
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_locked(2, &[200, 201, 202]).unwrap();

    wait_until(Duration::from_secs(1), || {
        write_calls(&right.log_snapshot()).contains(&(2, 3))
    });
    assert!(read_calls(&right.log_snapshot()).is_empty());
    assert_eq!(cache.activity_snapshot().dirty_block_count, 0);
}

#[test]
fn read_after_partial_write_reads_the_block_through_flush() {
    let (cache, right) = cache_with(8, 64);
    cache.write_locked(2, &[200, 201, 202]).unwrap();
    let mut buffer = [0u8; 8];

    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer, &[0, 1, 200, 201, 202, 5, 6, 7]);
    // 块内两端缺口合并成一次远端读，而不是逐段往返。
    assert_eq!(read_calls(&right.take_log()), vec![(0, 8)]);
    // flush 命中只返回块视图，不安装 resident。
    assert!(cache.debug_snapshot().resident.blocks.is_empty());
}

#[test]
fn flush_capacity_pressure_blocks_the_submit_until_pending_is_dispatched() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let mut config = test_config(8);
    config.large_write_bypass_bytes = 8;
    config.flush_pending_limit_bytes = 1;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    // 第一笔进入 inflight 并被阻塞，scheduler 无法再派发 pending。
    cache.write_locked(0, &[1u8; 8]).unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(1)));

    // 不重叠的提交已经超过 pending 字节上限。
    cache.write_locked(32, &[3u8; 8]).unwrap();

    let done = Arc::new(AtomicBool::new(false));
    let worker_cache = Arc::clone(&cache);
    let worker_done = Arc::clone(&done);
    let worker = thread::spawn(move || {
        worker_cache.write_locked(40, &[4u8; 8]).unwrap();
        worker_done.store(true, Ordering::Release);
    });

    thread::sleep(Duration::from_millis(100));
    assert!(
        !done.load(Ordering::Acquire),
        "submit must block while pending is over the byte limit"
    );

    gate.open(HookPoint::BeforeRightWrite);
    gate.release_all_current(HookPoint::BeforeRightWrite);
    worker.join().unwrap();
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    assert_eq!(right.storage_slice(0, 8), vec![1u8; 8]);
    assert_eq!(right.storage_slice(32, 8), vec![3u8; 8]);
    assert_eq!(right.storage_slice(40, 8), vec![4u8; 8]);
}

#[test]
fn failed_remote_read_releases_the_placeholder() {
    let failures = IoFailureController::new();
    failures.fail_once(IoOperation::Read, Some(0), CacheError::NotImplemented);
    let right = MemoryAtIo::with_failures(
        8,
        test_bytes(64),
        crate::test_support::IoTimings::default(),
        failures,
    );
    let cache = Cache::new(test_config(8), right.clone()).unwrap();
    let mut buffer = [0u8; 4];

    assert!(cache.read_locked(0, &mut buffer).is_err());

    // 失败必须撤销 LoadingRemote 占位，否则后续读会一直等待。
    cache.read_locked(0, &mut buffer).unwrap();
    assert_eq!(&buffer, &[0, 1, 2, 3]);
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
fn large_read_bypass_falls_back_when_flush_covers_the_range() {
    let mut config = test_config(8);
    config.large_read_bypass_bytes = 16;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();
    cache.write_locked(2, &[200, 201]).unwrap();
    let mut buffer = [0u8; 16];

    cache.read_locked(0, &mut buffer).unwrap();

    assert_eq!(&buffer[..8], &[0, 1, 200, 201, 4, 5, 6, 7]);
    // 覆盖块走 flush 补块，第二块按普通 miss 读远端。
    assert_eq!(read_calls(&right.take_log()), vec![(0, 8), (8, 8)]);
    let snapshot = cache.debug_snapshot();
    assert!(
        snapshot
            .resident
            .blocks
            .iter()
            .all(|block| block.block_index != 0)
    );
}

#[test]
fn large_write_bypass_submits_to_flush_directly() {
    let mut config = test_config(8);
    config.large_write_bypass_bytes = 8;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_locked(0, &[7u8; 8]).unwrap();

    let snapshot = cache.debug_snapshot();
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
fn writes_to_the_same_cold_block_merge_and_keep_the_latest_bytes() {
    let mut config = test_config(8);
    config.large_write_bypass_bytes = 8;
    let right = MemoryAtIo::from_bytes(8, test_bytes(64));
    let cache = Cache::new(config, right.clone()).unwrap();

    cache.write_locked(0, &[9u8; 8]).unwrap();
    cache.write_locked(2, &[7u8, 7]).unwrap();

    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    assert_eq!(right.storage_slice(0, 8), vec![9, 9, 7, 7, 9, 9, 9, 9]);
    assert!(read_calls(&right.take_log()).is_empty());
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
