//! 读一致性的时序回归：远端读、本地写提交/写回 ack 与 resident 安装之间的竞态。
//!
//! 这些用例都用 `ManualGateController` 把远端 I/O 卡在确定的位置，
//! 保证“旧字节已经读回 → 写完成 ack → 读线程才安装”的顺序可复现。
//! 刻意制造重叠时直接调用 Runtime，独立验证后台安装与重判，前台请求隔离见 range.rs。

use super::*;

fn zeroed_right(block: u32, total: usize) -> MemoryByteIo {
    MemoryByteIo::from_bytes(block, vec![0u8; total])
}

/// 第 1 项：跨块 span 读在远端 I/O 期间遇到写回 ack，安装时必须重新裁决。
#[test]
fn span_read_does_not_install_bytes_overwritten_by_a_later_ack() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::AfterRightRead);
    let mut config = test_config(8);
    config.fifo_capacity_blocks = 16;
    config.lru_capacity_blocks = 16;
    let right = zeroed_right(8, 64);
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    let reader_cache = Arc::clone(&cache);
    let reader = thread::spawn(move || {
        let mut buffer = [0u8; 16];
        reader_cache.runtime.read_at(0, &mut buffer).unwrap();
        buffer
    });

    // 远端 span 读 [0, 16) 已经返回全 0，读线程卡在安装之前。
    assert!(gate.wait_until_reached(HookPoint::AfterRightRead, 1, Duration::from_secs(1)));

    // 写 block 1 并等它真正 ack；此时旧 flush 记录已经消失。
    cache.write_at(8, &[7]).unwrap();
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    gate.open(HookPoint::AfterRightRead);
    let span = reader.join().unwrap();
    assert_eq!(span[0], 0, "跨块读应该返回它读到的远端数据");

    let mut value = [0u8; 1];
    cache.read_at(8, &mut value).unwrap();
    assert_eq!(
        value,
        [7],
        "span 读把写前的旧字节安装成了干净块，后续读命中旧值"
    );
}

/// 第 1 项：远端 span 读期间只重判与 flush 变更重叠的块，不因无关 ack 放弃整段。
#[test]
fn span_read_keeps_unrelated_blocks_when_a_flush_ack_happens_during_read() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::AfterRightRead);
    let mut config = test_config(8);
    config.fifo_capacity_blocks = 16;
    config.lru_capacity_blocks = 16;
    config.flush_merge_ttl = Duration::from_secs(30);
    let right = zeroed_right(8, 64);
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    let reader_cache = Arc::clone(&cache);
    let reader = thread::spawn(move || {
        let mut buffer = [0u8; 16];
        reader_cache.read_at(0, &mut buffer).unwrap();
        buffer
    });
    assert!(gate.wait_until_reached(HookPoint::AfterRightRead, 1, Duration::from_secs(1)));

    // 远端 span 读 [0, 16) 已经返回，期间只写并确认 span 之外的 block 4。
    cache.write_at(32, &[7u8; 8]).unwrap();
    cache.flush_and_wait(Duration::from_secs(1)).unwrap();

    gate.open(HookPoint::AfterRightRead);
    let span = reader.join().unwrap();
    assert_eq!(&span[..], &[0u8; 16]);
    assert_eq!(
        read_calls(&right.take_log()),
        vec![(0, 16)],
        "无关 flush ack 不应让 span 内的块退回逐块远端读"
    );

    // span 内的块已经机会性装入 resident，再次读取不再访问远端。
    let mut value = [0u8; 1];
    cache.read_at(0, &mut value).unwrap();
    assert_eq!(value, [0]);
    assert!(read_calls(&right.log_snapshot()).is_empty());

    let mut updated = [0u8; 1];
    cache.read_at(32, &mut updated).unwrap();
    assert_eq!(updated, [7]);
}

/// 第 1 项：executor 的预取附带块同样不能在写回 ack 之后安装旧值。
#[test]
fn readahead_does_not_install_bytes_overwritten_by_a_later_ack() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::AfterRightRead);
    let mut config = test_config(8);
    config.fifo_capacity_blocks = 16;
    config.lru_capacity_blocks = 16;
    config.readahead_bytes = 32;
    config.large_write_bypass_bytes = 8;
    let right = zeroed_right(8, 64);
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    // 第一次远端读推进预取爬坡（窗口 = 1 块）。
    let first_cache = Arc::clone(&cache);
    let first = thread::spawn(move || {
        let mut buffer = [0u8; 1];
        first_cache.read_at(0, &mut buffer).unwrap();
        buffer[0]
    });
    assert!(gate.wait_until_reached(HookPoint::AfterRightRead, 1, Duration::from_secs(1)));
    gate.release_one(HookPoint::AfterRightRead);
    assert_eq!(first.join().unwrap(), 0);

    // 第二次读 block 1：窗口放大到 4 块，附带块 2/3/4 一起读回。
    let reader_cache = Arc::clone(&cache);
    let reader = thread::spawn(move || {
        let mut buffer = [0u8; 1];
        reader_cache.read_at(8, &mut buffer).unwrap();
        buffer[0]
    });
    assert!(gate.wait_until_reached(HookPoint::AfterRightRead, 2, Duration::from_secs(1)));

    // 远端窗口 [8, 40) 已经返回全 0；写 block 3 并等 ack 之后才放行安装。
    cache.write_at(24, &[7u8; 8]).unwrap();
    wait_until(Duration::from_secs(1), || {
        cache.debug_snapshot().flush_ranges.is_empty()
    });
    gate.open(HookPoint::AfterRightRead);
    assert_eq!(reader.join().unwrap(), 0);

    let mut value = [0u8; 1];
    cache.read_at(24, &mut value).unwrap();
    assert_eq!(
        value,
        [7],
        "预取附带块把写前的旧字节安装成了干净块，后续读命中旧值"
    );
}

/// 第 2 项：淘汰脏块时提交 flush 会等待；等待期间同块的新写不能被清掉。
#[test]
fn dirty_victim_flush_keeps_writes_that_arrive_while_it_waits() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let mut config = test_config(8);
    // FIFO 两个位置、LRU 一个位置：LRU 里放一个脏块，阻止 FIFO 命中晋升，
    // 这样脏块能留在 FIFO 队首成为淘汰 victim。
    config.fifo_capacity_blocks = 2;
    config.lru_capacity_blocks = 1;
    config.flush_pending_limit_bytes = 8;
    config.large_write_bypass_bytes = 8;
    let right = zeroed_right(8, 64);
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    // 一整块旁路写进入 inflight，被写钩子挡住。
    cache.write_at(56, &[1u8; 8]).unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(1)));

    // 两笔不足整块的写进 pending（Hold），正好填满容量上限。
    cache.write_at(40, &[2u8; 4]).unwrap();
    cache.write_at(48, &[3u8; 4]).unwrap();

    // LRU 里放一个脏块（block 0），让 FIFO 命中无法晋升。
    cache.read_at(0, &mut [0u8; 1]).unwrap();
    cache.read_at(0, &mut [0u8; 1]).unwrap();
    cache.write_at(0, &[0x55]).unwrap();

    // FIFO 填满两个块：block 2（会被写脏，成为 victim）和 block 3。
    cache.read_at(16, &mut [0u8; 1]).unwrap();
    cache.read_at(24, &mut [0u8; 1]).unwrap();
    cache.write_at(16, &[0x55]).unwrap();

    // 读 block 4：FIFO 满，victim 是队首的脏块 2，flush 提交卡在容量等待。
    let done = Arc::new(AtomicBool::new(false));
    let victim_cache = Arc::clone(&cache);
    let victim_done = Arc::clone(&done);
    let victim = thread::spawn(move || {
        victim_cache.read_at(32, &mut [0u8; 1]).unwrap();
        victim_done.store(true, Ordering::Release);
    });
    thread::sleep(Duration::from_millis(100));
    assert!(
        !done.load(Ordering::Acquire),
        "脏 victim 的 flush 提交应该卡在容量等待"
    );

    // 等待期间写入同一块：这笔新写不能丢。
    cache.write_at(16, &[0x66]).unwrap();

    gate.open(HookPoint::BeforeRightWrite);
    wait_until(Duration::from_secs(5), || done.load(Ordering::Acquire));
    victim.join().unwrap();
    cache.flush_and_wait(Duration::from_secs(2)).unwrap();

    assert_eq!(
        right.storage_slice(16, 1),
        vec![0x66],
        "淘汰脏块时把等待期间的新写当成干净字节丢了"
    );
}

/// 第 3 项：普通写等容量期间目标块变 Ready，写返回后读必须看到新值。
#[test]
fn write_that_waits_for_capacity_sees_a_block_loaded_meanwhile() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let mut config = test_config(8);
    config.flush_pending_limit_bytes = 8;
    let right = zeroed_right(8, 64);
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    cache.write_at(16, &[1u8; 8]).unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(1)));
    cache.write_at(24, &[2u8; 4]).unwrap();
    cache.write_at(32, &[3u8; 4]).unwrap();

    // 这笔写到 block 5 的写会卡在容量等待。
    let done = Arc::new(AtomicBool::new(false));
    let writer_cache = Arc::clone(&cache);
    let writer_done = Arc::clone(&done);
    let writer = thread::spawn(move || {
        writer_cache.write_at(40, &[0x77u8; 4]).unwrap();
        writer_done.store(true, Ordering::Release);
    });
    thread::sleep(Duration::from_millis(100));
    assert!(
        !done.load(Ordering::Acquire),
        "写应该卡在 pending 容量等待上"
    );

    // 等待期间读把 block 5 从远端装进 resident（旧值全 0）。
    let mut before = [0u8; 4];
    cache.runtime.read_at(40, &mut before).unwrap();
    assert_eq!(before, [0u8; 4]);

    gate.open(HookPoint::BeforeRightWrite);
    wait_until(Duration::from_secs(5), || done.load(Ordering::Acquire));
    writer.join().unwrap();

    let mut after = [0u8; 4];
    cache.read_at(40, &mut after).unwrap();
    assert_eq!(
        after, [0x77u8; 4],
        "写等待期间块被装入 resident，写返回后读仍命中旧值"
    );

    cache.flush_and_wait(Duration::from_secs(2)).unwrap();
    assert_eq!(right.storage_slice(40, 4), vec![0x77u8; 4]);
}

/// 第 3 项：large write 旁路等容量期间目标块变 Ready，写返回后读必须看到新值。
#[test]
fn large_write_bypass_that_waits_for_capacity_sees_a_block_loaded_meanwhile() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let mut config = test_config(8);
    config.flush_pending_limit_bytes = 8;
    config.large_write_bypass_bytes = 8;
    let right = zeroed_right(8, 64);
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    cache.write_at(16, &[1u8; 8]).unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(1)));
    cache.write_at(24, &[2u8; 4]).unwrap();
    cache.write_at(32, &[3u8; 4]).unwrap();

    let done = Arc::new(AtomicBool::new(false));
    let writer_cache = Arc::clone(&cache);
    let writer_done = Arc::clone(&done);
    let writer = thread::spawn(move || {
        writer_cache.write_at(40, &[0x77u8; 8]).unwrap();
        writer_done.store(true, Ordering::Release);
    });
    thread::sleep(Duration::from_millis(100));
    assert!(
        !done.load(Ordering::Acquire),
        "旁路写应该卡在 pending 容量等待上"
    );

    let mut before = [0u8; 8];
    cache.runtime.read_at(40, &mut before).unwrap();
    assert_eq!(before, [0u8; 8]);

    gate.open(HookPoint::BeforeRightWrite);
    wait_until(Duration::from_secs(5), || done.load(Ordering::Acquire));
    writer.join().unwrap();

    let mut after = [0u8; 8];
    cache.read_at(40, &mut after).unwrap();
    assert_eq!(
        after, [0x77u8; 8],
        "旁路写等待期间块被装入 resident，写返回后读仍命中旧值"
    );

    cache.flush_and_wait(Duration::from_secs(2)).unwrap();
    assert_eq!(right.storage_slice(40, 8), vec![0x77u8; 8]);
}

/// 第 9 项：pending 正好等于上限时，容量等待者必须让调度器至少派发一个范围。
#[test]
fn capacity_waiter_is_dispatched_without_waiting_for_the_merge_window() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    // TTL 远大于测试时长：没有等待者时这些范围不会提前派发。
    let mut config = held_config(8);
    config.flush_pending_limit_bytes = 8;
    let right = zeroed_right(8, 64);
    let cache = Arc::new(
        Cache::new_for_test(config, right.clone(), TestHooks::with_gate(gate.clone())).unwrap(),
    );

    cache.write_at(0, &[1u8; 8]).unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(1)));
    cache.write_at(8, &[2u8; 4]).unwrap();
    cache.write_at(16, &[3u8; 4]).unwrap();

    let done = Arc::new(AtomicBool::new(false));
    let writer_cache = Arc::clone(&cache);
    let writer_done = Arc::clone(&done);
    let writer = thread::spawn(move || {
        writer_cache.write_at(24, &[4u8; 4]).unwrap();
        writer_done.store(true, Ordering::Release);
    });
    thread::sleep(Duration::from_millis(100));
    assert!(
        !done.load(Ordering::Acquire),
        "pending 已满，提交者应该等待容量"
    );

    gate.open(HookPoint::BeforeRightWrite);
    wait_until(Duration::from_secs(2), || done.load(Ordering::Acquire));
    writer.join().unwrap();
    cache.flush_and_wait(Duration::from_secs(2)).unwrap();

    assert_eq!(right.storage_slice(0, 8), vec![1u8; 8]);
    assert_eq!(right.storage_slice(8, 4), vec![2u8; 4]);
    assert_eq!(right.storage_slice(16, 4), vec![3u8; 4]);
    assert_eq!(right.storage_slice(24, 4), vec![4u8; 4]);
}
