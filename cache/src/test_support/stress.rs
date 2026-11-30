use std::time::Duration;

use crate::test_support::CacheSnapshot;
use crate::{AtIo, Cache, CacheConfig, CacheError};

/// 简单的 xorshift 随机数生成器，保证测试可复现。
#[derive(Debug, Clone)]
pub struct DeterministicRng {
    state: u64,
}

impl DeterministicRng {
    pub fn new(seed: u64) -> Self {
        Self {
            state: if seed == 0 {
                0x9E37_79B9_7F4A_7C15
            } else {
                seed
            },
        }
    }

    pub fn next_u64(&mut self) -> u64 {
        let mut value = self.state;
        value ^= value << 13;
        value ^= value >> 7;
        value ^= value << 17;
        self.state = value;
        value
    }

    pub fn next_range(&mut self, upper: usize) -> usize {
        if upper == 0 {
            return 0;
        }
        (self.next_u64() % upper as u64) as usize
    }
}

/// 远端数据的参考模型；测试用它校验 cache 最终有没有写回正确的字节。
#[derive(Debug, Clone)]
pub struct ReferenceModel {
    bytes: Vec<u8>,
}

impl ReferenceModel {
    pub fn from_bytes(bytes: Vec<u8>) -> Self {
        Self { bytes }
    }

    pub fn len(&self) -> usize {
        self.bytes.len()
    }

    pub fn is_empty(&self) -> bool {
        self.bytes.is_empty()
    }

    pub fn read(&self, offset: u64, length: usize) -> Vec<u8> {
        let start = offset as usize;
        self.bytes[start..start + length].to_vec()
    }

    pub fn write(&mut self, offset: u64, data: &[u8]) {
        let start = offset as usize;
        self.bytes[start..start + data.len()].copy_from_slice(data);
    }

    pub fn bytes(&self) -> &[u8] {
        &self.bytes
    }
}

pub fn assert_runtime_invariants<R>(cache: &Cache<R>, config: &CacheConfig) -> CacheSnapshot
where
    R: AtIo + 'static,
{
    let snapshot = cache.debug_snapshot();
    assert_snapshot_invariants(&snapshot, config);
    snapshot
}

pub fn assert_quiesced_invariants<R>(
    cache: &Cache<R>,
    config: &CacheConfig,
    timeout: Duration,
) -> CacheSnapshot
where
    R: AtIo + crate::test_support::TestAtIo + 'static,
{
    cache
        .flush_and_wait(timeout)
        .unwrap_or_else(|error| panic!("cache did not quiesce: {error:?}"));
    let snapshot = cache.debug_snapshot();
    assert!(
        snapshot.is_quiescent(),
        "snapshot not quiescent: {snapshot:?}"
    );
    assert_snapshot_invariants(&snapshot, config);
    snapshot
}

pub fn assert_snapshot_invariants(snapshot: &CacheSnapshot, config: &CacheConfig) {
    let block_size = config.block_size_bytes as usize;
    for block in &snapshot.resident.blocks {
        assert!(
            block.valid_len > 0 && block.valid_len <= block_size,
            "resident block {} has invalid valid_len {}",
            block.block_index,
            block.valid_len
        );
        for range in &block.dirty_ranges {
            assert!(
                range.start <= range.end && range.end <= block_size,
                "resident block {} dirty range out of bounds",
                block.block_index
            );
        }
    }
    let mut pending = snapshot
        .flush_ranges
        .iter()
        .filter(|range| !range.inflight)
        .collect::<Vec<_>>();
    let mut inflight = snapshot
        .flush_ranges
        .iter()
        .filter(|range| range.inflight)
        .collect::<Vec<_>>();
    pending.sort_by_key(|range| range.start);
    inflight.sort_by_key(|range| range.start);
    assert_non_overlapping(&pending, "pending");
    assert_non_overlapping(&inflight, "inflight");

    for entry in &snapshot.pre_write {
        assert!(
            entry.valid_len > 0 && entry.valid_len <= block_size,
            "pre_write block {} has invalid valid_len {}",
            entry.block_index,
            entry.valid_len
        );
    }
}

fn assert_non_overlapping(ranges: &[&crate::test_support::FlushRangeSnapshot], label: &str) {
    for pair in ranges.windows(2) {
        let (left, right) = (pair[0], pair[1]);
        assert!(
            left.start + left.len as u64 <= right.start,
            "flush {label} ranges overlap: {left:?} {right:?}"
        );
    }
}

pub fn assert_remote_matches_model(
    right: &crate::test_support::MemoryAtIo,
    model: &ReferenceModel,
) -> Result<(), CacheError> {
    let actual = right.storage_slice(0, model.len());
    assert_eq!(actual, model.bytes(), "remote bytes differ from model");
    Ok(())
}
