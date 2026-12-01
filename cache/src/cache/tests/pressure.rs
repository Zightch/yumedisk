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
    let right = MemoryAtIo::from_bytes(block, test_bytes(total));
    let cache = Cache::new(config.clone(), right.clone()).unwrap();
    let mut model = ReferenceModel::from_bytes(test_bytes(total));
    let mut rng = DeterministicRng::new(0xA11C_E501);
    let mut buffer = vec![0u8; 128];

    for step in 0..300 {
        if rng.next_u64() % 2 == 0 {
            let offset = rng.next_range(total);
            let max_len = (total - offset).min(96);
            let length = 1 + rng.next_range(max_len);
            let data = (0..length)
                .map(|index| (step as u8).wrapping_add(index as u8))
                .collect::<Vec<_>>();
            cache.write_locked(offset as u64, &data).unwrap();
            model.write(offset as u64, &data);
        } else {
            let offset = rng.next_range(total);
            let max_len = (total - offset).min(buffer.len());
            let length = 1 + rng.next_range(max_len);
            cache
                .read_locked(offset as u64, &mut buffer[..length])
                .unwrap();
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
    let right = MemoryAtIo::from_bytes(block, test_bytes(total));
    let cache = Cache::new(config.clone(), right.clone()).unwrap();
    let mut model = ReferenceModel::from_bytes(test_bytes(total));
    let mut rng = DeterministicRng::new(0xBADC_0FFE);

    for step in 0..80u64 {
        let offset = rng.next_range(total);
        let max_len = (total - offset).min(3);
        let length = 1 + rng.next_range(max_len);
        let data = vec![(step as u8).wrapping_mul(3); length];
        cache.write_locked(offset as u64, &data).unwrap();
        model.write(offset as u64, &data);
        if step % 10 == 0 {
            assert_runtime_invariants(&cache, &config);
        }
    }

    assert_quiesced_invariants(&cache, &config, Duration::from_secs(2));
    assert_remote_matches_model(&right, &model).unwrap();
}
