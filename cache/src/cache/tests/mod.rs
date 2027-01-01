mod basics;
mod byteio_api;
mod concurrency;
mod consistency;
mod diagnostics;
mod flush;
mod io_paths;
mod pressure;
mod range;
mod resident;

pub(super) use std::sync::Arc;
pub(super) use std::sync::atomic::{AtomicBool, Ordering};
pub(super) use std::thread;
pub(super) use std::time::Duration;

pub(super) use super::Cache;
pub(super) use crate::test_support::{
    HookPoint, IoFailureController, IoLogEntry, IoOperation, ManualGateController, MemoryByteIo,
    TestHooks, wait_until,
};
pub(super) use byteio::Status;
pub(super) use crate::{CacheConfig, CacheError};

pub(super) fn test_config(block_size: u32) -> CacheConfig {
    CacheConfig {
        fifo_capacity_blocks: 4,
        lru_capacity_blocks: 4,
        block_size_bytes: block_size,
        dirty_scan_interval: Duration::from_secs(60),
        flush_io_parallelism: 2,
        flush_merge_ttl: Duration::from_millis(200),
        flush_pending_limit_bytes: 64 * 1024,
        flush_batch_max_bytes: 16 * 1024,
        readahead_bytes: 0,
        large_read_bypass_bytes: 0,
        large_write_bypass_bytes: 0,
    }
}

pub(super) fn test_bytes(length: usize) -> Vec<u8> {
    (0..length).map(|index| index as u8).collect()
}

/// 合并窗口远大于测试时长，用来观察“提交后仍停在 pending”的状态。
pub(super) fn held_config(block_size: u32) -> CacheConfig {
    let mut config = test_config(block_size);
    config.flush_merge_ttl = Duration::from_secs(30);
    config
}

pub(super) fn cache_with(block_size: u32, length: usize) -> (Cache<MemoryByteIo>, MemoryByteIo) {
    let right = MemoryByteIo::from_bytes(block_size, test_bytes(length));
    let cache = Cache::new(test_config(block_size), right.clone()).unwrap();
    (cache, right)
}

pub(super) fn read_calls(log: &[IoLogEntry]) -> Vec<(u64, usize)> {
    log.iter()
        .filter(|entry| entry.operation == IoOperation::Read)
        .map(|entry| (entry.offset, entry.length))
        .collect()
}

pub(super) fn write_calls(log: &[IoLogEntry]) -> Vec<(u64, usize)> {
    log.iter()
        .filter(|entry| entry.operation == IoOperation::Write)
        .map(|entry| (entry.offset, entry.length))
        .collect()
}

pub(super) fn open_all_hooks_except(gate: &ManualGateController, blocked: HookPoint) {
    for point in [
        HookPoint::DebugSnapshot,
        HookPoint::BeforeRightRead,
        HookPoint::AfterRightRead,
        HookPoint::BeforeRightWrite,
        HookPoint::AfterRightWrite,
        HookPoint::AfterFlushRightWrite,
    ] {
        if point != blocked {
            gate.open(point);
        }
    }
}
