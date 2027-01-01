use super::*;
use crate::test_support::{
    DeterministicRng, ReferenceModel, assert_quiesced_invariants, assert_remote_matches_model,
    assert_runtime_invariants,
};

#[test]
fn randomized_reads_and_writes_match_reference_model() {
    let block = 64u32;
    let total = 16 * 64usize;
    let mut config = test_config(block);
    config.fifo_capacity_blocks = 8;
    config.lru_capacity_blocks = 8;
    config.flush_pending_limit_bytes = 512;
    let right = MemoryByteIo::from_bytes(block, test_bytes(total));
    let cache = Cache::new(config, right.clone()).unwrap();
    let mut model = ReferenceModel::from_bytes(test_bytes(total));
    let mut rng = DeterministicRng::new(0xA11C_E501);
    let mut buffer = [0u8; 128];

    for step in 0..300 {
        if rng.next_u64().is_multiple_of(2) {
            let offset = rng.next_range(total);
            let max_len = (total - offset).min(96);
            let length = 1 + rng.next_range(max_len);
            let data = (0..length)
                .map(|index| (step as u8).wrapping_add(index as u8))
                .collect::<Vec<_>>();
            cache.write_at(offset as u64, &data).unwrap();
            model.write(offset as u64, &data);
        } else {
            let offset = rng.next_range(total);
            let max_len = (total - offset).min(buffer.len());
            let length = 1 + rng.next_range(max_len);
            cache.read_at(offset as u64, &mut buffer[..length]).unwrap();
            assert_eq!(
                &buffer[..length],
                model.read(offset as u64, length).as_slice(),
                "read mismatch at step {step} offset={offset} length={length}"
            );
        }

        if step % 37 == 0 {
            assert_runtime_invariants(&cache, &config);
        }
    }

    assert_quiesced_invariants(&cache, &config, Duration::from_secs(2));
    assert_remote_matches_model(&right, &model).unwrap();
}

#[test]
fn quiesce_after_many_partial_writes_keeps_exact_ranges() {
    let block = 8u32;
    let total = 64usize;
    let mut config = test_config(block);
    config.flush_pending_limit_bytes = 32;
    let right = MemoryByteIo::from_bytes(block, test_bytes(total));
    let cache = Cache::new(config, right.clone()).unwrap();
    let mut model = ReferenceModel::from_bytes(test_bytes(total));
    let mut rng = DeterministicRng::new(0xBADC_0FFE);

    for step in 0..80u64 {
        let offset = rng.next_range(total);
        let max_len = (total - offset).min(3);
        let length = 1 + rng.next_range(max_len);
        let data = vec![(step as u8).wrapping_mul(3); length];
        cache.write_at(offset as u64, &data).unwrap();
        model.write(offset as u64, &data);
        if step % 10 == 0 {
            assert_runtime_invariants(&cache, &config);
        }
    }

    assert_quiesced_invariants(&cache, &config, Duration::from_secs(2));
    assert_remote_matches_model(&right, &model).unwrap();
}

#[test]
fn repeated_small_writes_coalesce_without_backend_read_or_write_amplification() {
    use crate::test_support::PerfScope;
    const BLOCK: usize = 4096;
    const COUNT: usize = 128;
    let mut config = held_config(BLOCK as u32);
    config.flush_pending_limit_bytes = COUNT * 512;
    config.flush_batch_max_bytes = config.flush_pending_limit_bytes;
    let right = MemoryByteIo::from_bytes(BLOCK as u32, vec![0; BLOCK * COUNT]);
    let cache = Cache::new(config, right.clone()).unwrap();
    let scope = PerfScope::start(&cache);
    for pass in 1..=4 {
        for block in 0..COUNT {
            cache
                .write_at((block * BLOCK + 512) as u64, &[pass; 512])
                .unwrap();
        }
    }
    assert!(right.log_snapshot().is_empty());
    cache.flush_and_wait(Duration::from_secs(3)).unwrap();
    let report = scope.finish(&cache, 0, 4 * COUNT * 512);
    assert_eq!(report.right_read_ops, 0);
    assert_eq!(report.right_write_ops, COUNT);
    assert_eq!(report.right_write_bytes, COUNT * 512);
    assert_eq!(report.backend_write_amplification(), 0.25);
    for index in 0..COUNT {
        assert_eq!(right.storage_slice(index * BLOCK + 512, 512), [4; 512]);
    }
}

#[test]
fn repeated_hot_reads_do_not_issue_backend_io() {
    use crate::test_support::PerfScope;
    let mut config = test_config(4096);
    config.fifo_capacity_blocks = 64;
    config.lru_capacity_blocks = 64;
    let (size, block) = (64 * 4096, 4096);
    let right = MemoryByteIo::from_bytes(block as u32, test_bytes(size));
    let cache = Cache::new(config, right).unwrap();
    cache.read_at(0, &mut vec![0; size]).unwrap();
    let scope = PerfScope::start(&cache);
    let mut buffer = [0; 4096];
    for offset in (0..size).step_by(block) {
        cache.read_at(offset as u64, &mut buffer).unwrap();
    }
    let report = scope.finish(&cache, size, 0);
    assert_eq!(report.right_read_ops, 0);
    assert_eq!(report.right_write_ops, 0);
}
