use std::sync::{Arc, Barrier};
use std::thread;
use std::time::{Duration, Instant};

use crate::cache::heavy_io_gate::{
    DEFAULT_GLOBAL_HEAVY_IO_PARALLELISM, DEFAULT_RIGHT_HEAVY_IO_PARALLELISM,
};
use crate::test_support::{
    HookPoint, IoTimings, ManualGateController, MemoryAtIo, PerfScope, TestHooks, TestTempDir,
    assert_quiesced_invariants, wait_until,
};
use crate::{Cache, CacheConfig, TempBackendKind};

const BLOCK_SIZE: u32 = 4096;

fn perf_config(
    temp_dir: &TestTempDir,
    fifo_capacity_blocks: usize,
    lru_capacity_blocks: usize,
    dirty_scan_interval: Duration,
    temp_slots: usize,
    temp_io_parallelism: usize,
) -> CacheConfig {
    CacheConfig {
        fifo_capacity_blocks,
        lru_capacity_blocks,
        block_size_bytes: BLOCK_SIZE,
        dirty_scan_interval,
        temp_io_parallelism,
        pre_write_slots: 64,
        pre_write_ttl: Duration::from_millis(200),
        temp_backend: TempBackendKind::File,
        temp_slots,
        temp_dir: temp_dir.path().to_path_buf(),
    }
}

fn test_bytes(length: usize) -> Vec<u8> {
    (0..length).map(|index| (index % 251) as u8).collect()
}

fn print_perf_report(name: &str, report: &crate::test_support::PerfReport) {
    eprintln!("{name}: {report:?}");
}

fn open_all_hooks_except(gate: &ManualGateController, blocked: HookPoint) {
    for point in [
        HookPoint::DebugSnapshot,
        HookPoint::BeforeRightRead,
        HookPoint::AfterRightRead,
        HookPoint::BeforeRightWrite,
        HookPoint::AfterRightWrite,
        HookPoint::AfterTempRightWriteAckBeforeRetire,
        HookPoint::BeforeDirtyVictimSpillTempWrite,
        HookPoint::AfterDirtyVictimSpillTempWrite,
    ] {
        if point != blocked {
            gate.open(point);
        }
    }
}

#[test]
fn perf_p0_hot_read_second_pass_is_backend_free() {
    let temp_dir = TestTempDir::with_prefix("cache-perf-p0");
    let logical_len = BLOCK_SIZE as usize * 4;
    let storage = test_bytes(BLOCK_SIZE as usize * 8);
    let right = MemoryAtIo::with_timings(
        BLOCK_SIZE,
        storage.clone(),
        IoTimings {
            read_delay: Duration::from_millis(25),
            write_delay: Duration::ZERO,
        },
    );
    let config = perf_config(&temp_dir, 4, 4, Duration::from_secs(1), 2, 2);
    let cache = Cache::new(config.clone(), right).unwrap();

    let mut cold_buffer = vec![0u8; logical_len];
    let cold_scope = PerfScope::start(&cache);
    cache.read_locked(0, &mut cold_buffer).unwrap();
    let cold = cold_scope.finish(&cache, logical_len, 0);

    let mut hot_buffer = vec![0u8; logical_len];
    let hot_scope = PerfScope::start(&cache);
    cache.read_locked(0, &mut hot_buffer).unwrap();
    let hot = hot_scope.finish(&cache, logical_len, 0);
    print_perf_report("perf_p0_cold", &cold);
    print_perf_report("perf_p0_hot", &hot);

    assert_eq!(cold_buffer, storage[..logical_len].to_vec());
    assert_eq!(hot_buffer, cold_buffer);
    assert_eq!(cold.right_read_ops, 4);
    assert_eq!(cold.right_read_bytes, logical_len);
    assert_eq!(cold.temp_read_ops, 0);
    assert_eq!(cold.temp_write_ops, 0);
    assert_eq!(hot.right_read_ops, 0);
    assert_eq!(hot.right_read_bytes, 0);
    assert_eq!(hot.temp_read_ops, 0);
    assert_eq!(hot.temp_write_ops, 0);
    assert!(
        hot.elapsed.as_nanos() * 5 < cold.elapsed.as_nanos(),
        "expected hot read to be at least 5x faster: cold={:?}, hot={:?}",
        cold.elapsed,
        hot.elapsed
    );

    assert_quiesced_invariants(&cache, &config, Duration::from_secs(1));
}

#[test]
fn perf_p1_cold_read_keeps_backend_parallelism() {
    let temp_dir = TestTempDir::with_prefix("cache-perf-p1");
    let thread_count = 8usize;
    let logical_len = BLOCK_SIZE as usize * thread_count;
    let read_delay = Duration::from_millis(40);
    let right = MemoryAtIo::with_timings(
        BLOCK_SIZE,
        test_bytes(logical_len),
        IoTimings {
            read_delay,
            write_delay: Duration::ZERO,
        },
    );
    let config = perf_config(&temp_dir, 8, 8, Duration::from_secs(1), 2, 2);
    let cache = Arc::new(Cache::new(config.clone(), right).unwrap());
    let start_barrier = Arc::new(Barrier::new(thread_count + 1));

    let scope = PerfScope::start(cache.as_ref());
    let workers = (0..thread_count)
        .map(|index| {
            let cache = Arc::clone(&cache);
            let start_barrier = Arc::clone(&start_barrier);
            thread::spawn(move || {
                let mut buffer = vec![0u8; BLOCK_SIZE as usize];
                start_barrier.wait();
                cache
                    .read_locked(index as u64 * BLOCK_SIZE as u64, &mut buffer)
                    .unwrap();
                buffer
            })
        })
        .collect::<Vec<_>>();

    start_barrier.wait();
    for worker in workers {
        let buffer = worker.join().unwrap();
        assert_eq!(buffer.len(), BLOCK_SIZE as usize);
    }
    let report = scope.finish(cache.as_ref(), logical_len, 0);
    print_perf_report("perf_p1", &report);

    assert_eq!(report.right_read_ops, thread_count);
    assert_eq!(report.right_read_bytes, logical_len);
    assert!(
        report.peak_right_in_flight >= 4,
        "expected backend in-flight peak >= 4, got {}",
        report.peak_right_in_flight
    );

    assert_quiesced_invariants(cache.as_ref(), &config, Duration::from_secs(1));
}

#[test]
fn perf_p2_full_block_cold_write_avoids_read_before_write() {
    let temp_dir = TestTempDir::with_prefix("cache-perf-p2");
    let block_count = 4usize;
    let logical_len = BLOCK_SIZE as usize * block_count;
    let right = MemoryAtIo::from_bytes(BLOCK_SIZE, test_bytes(logical_len));
    let config = perf_config(&temp_dir, 2, 2, Duration::from_millis(1), 2, 2);
    let cache = Cache::new(config.clone(), right.clone()).unwrap();
    let mut expected = test_bytes(logical_len);

    let scope = PerfScope::start(&cache);
    for block_index in 0..block_count {
        let offset = block_index as u64 * BLOCK_SIZE as u64;
        let data = vec![0xA0 + block_index as u8; BLOCK_SIZE as usize];
        cache.write_locked(offset, &data).unwrap();
        let start = block_index * BLOCK_SIZE as usize;
        let end = start + BLOCK_SIZE as usize;
        expected[start..end].copy_from_slice(&data);
    }
    cache.flush_and_wait(Duration::from_secs(2)).unwrap();
    let report = scope.finish(&cache, 0, logical_len);
    print_perf_report("perf_p2", &report);

    assert_eq!(right.storage_slice(0, logical_len), expected);
    assert_eq!(
        report.right_read_ops, 0,
        "full-block cold write should avoid read-before-write under pre_write v1"
    );
    assert_eq!(report.right_read_bytes, 0);
    assert_eq!(report.right_write_bytes, logical_len);

    assert_quiesced_invariants(&cache, &config, Duration::from_secs(1));
}

#[test]
fn perf_p3_partial_write_reads_once_per_unique_block() {
    let temp_dir = TestTempDir::with_prefix("cache-perf-p3");
    let block_count = 6usize;
    let storage_len = BLOCK_SIZE as usize * block_count;
    let right = MemoryAtIo::from_bytes(BLOCK_SIZE, test_bytes(storage_len));
    let config = perf_config(&temp_dir, 4, 4, Duration::from_millis(1), 2, 2);
    let cache = Cache::new(config.clone(), right.clone()).unwrap();
    let mut expected = test_bytes(storage_len);
    let patch_len = 512usize;
    let touched_blocks = [0usize, 2, 4];
    let writes_per_block = 4usize;

    let scope = PerfScope::start(&cache);
    for block_index in touched_blocks {
        for patch_index in 0..writes_per_block {
            let offset = block_index * BLOCK_SIZE as usize + patch_index * patch_len;
            let data = vec![0x30 + block_index as u8 + patch_index as u8; patch_len];
            cache.write_locked(offset as u64, &data).unwrap();
            expected[offset..offset + patch_len].copy_from_slice(&data);
        }
    }
    cache.flush_and_wait(Duration::from_secs(2)).unwrap();
    let report = scope.finish(
        &cache,
        0,
        touched_blocks.len() * writes_per_block * patch_len,
    );
    print_perf_report("perf_p3", &report);

    assert_eq!(right.storage_slice(0, storage_len), expected);
    assert_eq!(report.right_read_ops, touched_blocks.len());
    assert_eq!(
        report.right_read_bytes,
        touched_blocks.len() * BLOCK_SIZE as usize
    );

    assert_quiesced_invariants(&cache, &config, Duration::from_secs(1));
}

#[test]
fn perf_p4_temp_slot_wait_does_not_block_resident_hit() {
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let temp_dir = TestTempDir::with_prefix("cache-perf-p4");
    let storage_len = BLOCK_SIZE as usize * 8;
    let initial = test_bytes(storage_len);
    let right = MemoryAtIo::from_bytes(BLOCK_SIZE, initial.clone());
    let config = perf_config(&temp_dir, 1, 1, Duration::from_secs(60), 1, 1);
    let cache = Arc::new(
        Cache::new_for_test(
            config.clone(),
            right.clone(),
            TestHooks::with_gate(gate.clone()),
        )
        .unwrap(),
    );
    let resident_block_base = BLOCK_SIZE as u64 * 3;

    cache
        .read_locked(resident_block_base, &mut [0u8; 1])
        .unwrap();
    cache
        .read_locked(resident_block_base, &mut [0u8; 1])
        .unwrap();
    cache
        .write_locked(0, &vec![0xA1; BLOCK_SIZE as usize])
        .unwrap();
    assert!(gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(2)));
    cache.read_locked(BLOCK_SIZE as u64, &mut [0u8; 1]).unwrap();
    cache
        .read_locked(BLOCK_SIZE as u64 * 2, &mut [0u8; 1])
        .unwrap();
    cache
        .patch_resident_for_test(2, 36..38, &[210, 211])
        .unwrap();
    let _ = cache.right().take_log();

    let scope = PerfScope::start(cache.as_ref());
    let waiting_cache = Arc::clone(&cache);
    let waiting = thread::spawn(move || {
        let mut buffer = [0u8; 1];
        waiting_cache
            .read_locked(BLOCK_SIZE as u64 * 4, &mut buffer)
            .unwrap();
        buffer[0]
    });

    wait_until(Duration::from_secs(1), || {
        cache.debug_snapshot().foreground_dirty_eviction_waiters > 0
    });

    let mut hit_buffer = vec![0u8; 4];
    let hit_started_at = Instant::now();
    cache
        .read_locked(resident_block_base, &mut hit_buffer)
        .unwrap();
    cache
        .write_locked(resident_block_base + 4, &[250, 251])
        .unwrap();
    let resident_hit_elapsed = hit_started_at.elapsed();

    gate.release_one(HookPoint::BeforeRightWrite);
    assert_eq!(waiting.join().unwrap(), initial[BLOCK_SIZE as usize * 4]);
    let report = scope.finish(cache.as_ref(), 5, 2);
    print_perf_report("perf_p4", &report);

    assert_eq!(
        hit_buffer,
        initial[BLOCK_SIZE as usize * 3..BLOCK_SIZE as usize * 3 + 4].to_vec()
    );
    assert!(
        report.wait_temp_slot_count >= 1,
        "expected temp-slot waits under pressure, report={report:?}"
    );
    assert!(
        !report.wait_temp_slot_time.is_zero(),
        "expected temp-slot wait time to be observable, report={report:?}"
    );
    assert!(
        resident_hit_elapsed < Duration::from_millis(30),
        "resident hit should stay fast under temp pressure: {:?}",
        resident_hit_elapsed
    );

    gate.open(HookPoint::BeforeRightWrite);
    cache.flush_and_wait(Duration::from_secs(2)).unwrap();
    assert_quiesced_invariants(cache.as_ref(), &config, Duration::from_secs(2));
}

#[test]
fn perf_p5_multi_flight_temp_flush_reaches_concurrency() {
    let temp_dir = TestTempDir::with_prefix("cache-perf-p5");
    let temp_slots = 16usize;
    let temp_io_parallelism = 4usize;
    let block_count = 8usize;
    let storage_len = BLOCK_SIZE as usize * block_count;
    let write_delay = Duration::from_millis(50);
    let right = MemoryAtIo::with_timings(
        BLOCK_SIZE,
        test_bytes(storage_len),
        IoTimings {
            read_delay: Duration::ZERO,
            write_delay,
        },
    );
    let config = perf_config(
        &temp_dir,
        2,
        2,
        Duration::from_millis(1),
        temp_slots,
        temp_io_parallelism,
    );
    let cache = Cache::new(config.clone(), right).unwrap();

    let scope = PerfScope::start(&cache);
    for block_index in 0..block_count {
        let offset = block_index as u64 * BLOCK_SIZE as u64;
        let data = vec![0xB0 + block_index as u8; BLOCK_SIZE as usize];
        cache.write_locked(offset, &data).unwrap();
    }
    cache.flush_and_wait(Duration::from_secs(5)).unwrap();
    let report = scope.finish(&cache, 0, BLOCK_SIZE as usize * block_count);
    print_perf_report("perf_p5", &report);

    assert!(
        report.peak_temp_flush_in_flight >= 2,
        "expected peak_temp_flush_in_flight >= 2, got {}. report={report:?}",
        report.peak_temp_flush_in_flight,
    );
    assert!(
        report.peak_temp_flush_in_flight <= temp_io_parallelism,
        "flush in-flight peak must respect temp_io_parallelism={}, got {}. report={report:?}",
        temp_io_parallelism,
        report.peak_temp_flush_in_flight,
    );
    assert!(
        report.peak_temp_live >= 2,
        "expected peak_temp_live >= 2, got {}",
        report.peak_temp_live,
    );
    assert!(
        report.temp_flush_completions
            >= block_count - config.fifo_capacity_blocks - config.lru_capacity_blocks,
        "expected flush completions >= spilled block count, got {}",
        report.temp_flush_completions,
    );

    assert_quiesced_invariants(&cache, &config, Duration::from_secs(1));
}

fn run_perf_p6_pressure_case(
    label: &str,
    temp_io_parallelism: usize,
) -> (
    crate::test_support::PerfReport,
    crate::test_support::PerfReport,
    crate::test_support::PerfReport,
) {
    let temp_dir = TestTempDir::with_prefix(&format!("cache-perf-p6-{label}"));
    let temp_slots = 64usize;
    let writer_count = 64usize;
    let block_count = 160usize;
    let storage_len = BLOCK_SIZE as usize * (block_count + 8);
    let right = MemoryAtIo::with_timings(
        BLOCK_SIZE,
        test_bytes(storage_len),
        IoTimings {
            read_delay: Duration::from_millis(8),
            write_delay: Duration::from_millis(25),
        },
    );
    let config = perf_config(
        &temp_dir,
        8,
        8,
        Duration::from_millis(1),
        temp_slots,
        temp_io_parallelism,
    );
    let cache = Arc::new(Cache::new(config.clone(), right).unwrap());
    let hot_block_index = block_count as u64 + 1;
    let hot_block_base = hot_block_index * BLOCK_SIZE as u64;

    cache.read_locked(hot_block_base, &mut [0u8; 64]).unwrap();
    cache.read_locked(hot_block_base, &mut [0u8; 64]).unwrap();

    let start_barrier = Arc::new(Barrier::new(writer_count + 1));
    let pressure_scope = PerfScope::start(cache.as_ref());
    let workers = (0..writer_count)
        .map(|index| {
            let cache = Arc::clone(&cache);
            let start_barrier = Arc::clone(&start_barrier);
            thread::spawn(move || {
                let offset = index as u64 * BLOCK_SIZE as u64;
                let data = vec![0x80 + (index % 31) as u8; BLOCK_SIZE as usize];
                start_barrier.wait();
                cache.write_locked(offset, &data).unwrap();
            })
        })
        .collect::<Vec<_>>();

    start_barrier.wait();
    for worker in workers {
        worker.join().unwrap();
    }
    let target_snapshot_writes = writer_count.min(16);
    let target_flush_completions = temp_io_parallelism.min(2);
    wait_until(Duration::from_secs(1), || {
        let concurrency = cache.temp_concurrency_snapshot();
        concurrency.snapshot_write_completions >= target_snapshot_writes
            && concurrency.flush_completions >= target_flush_completions
    });
    let pressure_report =
        pressure_scope.finish(cache.as_ref(), 0, writer_count * BLOCK_SIZE as usize);
    print_perf_report(&format!("perf_p6_{label}_pressure"), &pressure_report);

    let cold_write_scope = PerfScope::start(cache.as_ref());
    let cold_write_offset = (block_count as u64 + 2) * BLOCK_SIZE as u64;
    let cold_write_data = vec![0xCC; BLOCK_SIZE as usize];
    cache
        .write_locked(cold_write_offset, &cold_write_data)
        .unwrap();
    let cold_write_report = cold_write_scope.finish(cache.as_ref(), 0, BLOCK_SIZE as usize);
    print_perf_report(
        &format!("perf_p6_{label}_cold_write_under_pressure"),
        &cold_write_report,
    );

    let hot_hit_scope = PerfScope::start(cache.as_ref());
    for _ in 0..128usize {
        let mut buffer = [0u8; 64];
        cache.read_locked(hot_block_base, &mut buffer).unwrap();
    }
    let hot_hit_report = hot_hit_scope.finish(cache.as_ref(), 128 * 64, 0);
    print_perf_report(
        &format!("perf_p6_{label}_hot_hit_under_pressure"),
        &hot_hit_report,
    );

    assert_eq!(pressure_report.foreground_heavy_io.temp_write_ops, 0);
    assert_eq!(pressure_report.foreground_heavy_io.temp_read_ops, 0);
    assert_eq!(pressure_report.foreground_heavy_io.right_read_ops, 0);
    assert_eq!(pressure_report.foreground_heavy_io.right_write_ops, 0);
    assert!(
        pressure_report.worker_heavy_io.temp_write_ops > 0,
        "expected worker temp writes after orchestration rewrite, report={pressure_report:?}"
    );
    assert_eq!(hot_hit_report.right_read_ops, 0);
    assert_eq!(hot_hit_report.foreground_heavy_io.right_read_ops, 0);
    assert_eq!(hot_hit_report.foreground_heavy_io.temp_read_ops, 0);

    cache.flush_and_wait(Duration::from_secs(10)).unwrap();
    assert_quiesced_invariants(cache.as_ref(), &config, Duration::from_secs(2));

    (pressure_report, cold_write_report, hot_hit_report)
}

#[test]
fn perf_p6_pressure_compares_tempio64_and_4() {
    let (pressure64, cold64, hot64) = run_perf_p6_pressure_case("tempio64", 64);
    let (pressure4, cold4, hot4) = run_perf_p6_pressure_case("tempio4", 4);

    assert!(
        pressure64.peak_temp_flush_in_flight >= 8,
        "expected tempio64 pressure to form multi-flight flush, report={pressure64:?}"
    );
    assert!(
        pressure64.peak_temp_flush_in_flight <= 64,
        "tempio64 flush peak must stay within budget, report={pressure64:?}"
    );
    assert!(
        pressure4.peak_temp_flush_in_flight >= 2,
        "expected tempio4 pressure to form multi-flight flush, report={pressure4:?}"
    );
    assert!(
        pressure4.peak_temp_flush_in_flight <= 4,
        "tempio4 flush peak must stay within budget, report={pressure4:?}"
    );
    assert!(
        pressure64.peak_temp_flush_in_flight >= pressure4.peak_temp_flush_in_flight,
        "tempio64 should not flush less concurrently than tempio4: 64={pressure64:?}, 4={pressure4:?}"
    );
    assert_eq!(hot64.right_read_ops, 0);
    assert_eq!(hot4.right_read_ops, 0);
    assert_eq!(hot64.foreground_heavy_io.right_read_ops, 0);
    assert_eq!(hot4.foreground_heavy_io.right_read_ops, 0);
    assert_eq!(hot64.foreground_heavy_io.temp_read_ops, 0);
    assert_eq!(hot4.foreground_heavy_io.temp_read_ops, 0);
    assert_eq!(cold64.foreground_heavy_io.temp_write_ops, 0);
    assert_eq!(cold4.foreground_heavy_io.temp_write_ops, 0);
    assert!(cold64.worker_heavy_io.temp_write_ops > 0);
    assert!(cold4.worker_heavy_io.temp_write_ops > 0);
    assert!(
        pressure64.heavy_io_gate.peak_global_in_flight <= DEFAULT_GLOBAL_HEAVY_IO_PARALLELISM,
        "tempio64 global heavy-io peak must stay within gate, report={pressure64:?}"
    );
    assert!(
        pressure4.heavy_io_gate.peak_global_in_flight <= DEFAULT_GLOBAL_HEAVY_IO_PARALLELISM,
        "tempio4 global heavy-io peak must stay within gate, report={pressure4:?}"
    );
    assert!(
        pressure64.heavy_io_gate.peak_right_in_flight <= DEFAULT_RIGHT_HEAVY_IO_PARALLELISM,
        "tempio64 right heavy-io peak must stay within gate, report={pressure64:?}"
    );
    assert!(
        pressure4.heavy_io_gate.peak_right_in_flight <= DEFAULT_RIGHT_HEAVY_IO_PARALLELISM,
        "tempio4 right heavy-io peak must stay within gate, report={pressure4:?}"
    );
    assert!(
        pressure64.heavy_io_gate.peak_right_in_flight >= 2,
        "tempio64 pressure must still form multi-flight right io under gate, report={pressure64:?}"
    );
    assert!(
        pressure4.heavy_io_gate.peak_right_in_flight >= 2,
        "tempio4 pressure must still form multi-flight right io under gate, report={pressure4:?}"
    );
}
