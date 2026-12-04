use std::time::Duration;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CacheConfig {
    pub fifo_capacity_blocks: usize,
    pub lru_capacity_blocks: usize,
    pub block_size_bytes: u32,
    pub dirty_scan_interval: Duration,
    pub flush_io_parallelism: usize,
    /// flush 合并窗口：`Hold` 提交在这个窗口内等待后续写合并。
    pub flush_merge_ttl: Duration,
    /// flush pending 的字节上限；超过后新提交阻塞，调度器先发最老范围。
    pub flush_pending_limit_bytes: usize,
    /// 单批派发的字节软上限；单个超大范围不拆分。
    pub flush_batch_max_bytes: usize,
    pub readahead_bytes: u32,
    pub large_read_bypass_bytes: u32,
    pub large_write_bypass_bytes: u32,
}

/// Default number of concurrent flush (send) workers. This is also the upper
/// bound the heavy-I/O gate allows for `HeavyIoBudgetClass::Right`; both values
/// must stay in sync, otherwise extra workers only park on the gate.
pub const DEFAULT_FLUSH_IO_PARALLELISM: usize = 4;

/// Default tuning for a network-disk cache. Both hosts use these values so a
/// network disk behaves the same regardless of which host mounts it.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct NetworkCacheDefaults {
    pub fifo_capacity_blocks: usize,
    pub lru_capacity_blocks: usize,
    pub block_size_bytes: u32,
    pub dirty_scan_interval: Duration,
    pub flush_io_parallelism: usize,
    pub flush_merge_ttl: Duration,
    pub flush_pending_limit_bytes: usize,
    pub flush_batch_max_bytes: usize,
    pub readahead_bytes: u32,
    pub large_read_bypass_bytes: u32,
    pub large_write_bypass_bytes: u32,
}

impl Default for NetworkCacheDefaults {
    fn default() -> Self {
        Self {
            fifo_capacity_blocks: 1536 * 8,
            lru_capacity_blocks: 768 * 8,
            block_size_bytes: 4 * 1024,
            dirty_scan_interval: Duration::from_millis(100),
            flush_io_parallelism: DEFAULT_FLUSH_IO_PARALLELISM,
            flush_merge_ttl: Duration::from_secs(3),
            flush_pending_limit_bytes: 64 * 1024 * 1024,
            flush_batch_max_bytes: 4 * 1024 * 1024,
            readahead_bytes: 32 * 1024,
            large_read_bypass_bytes: 64 * 1024,
            large_write_bypass_bytes: 64 * 1024,
        }
    }
}

/// Maximum time a network media waits for cache quiescence on close.
pub const NETWORK_QUIESCE_TIMEOUT: Duration = Duration::from_secs(5);
/// Upper bound for a single readahead window.
pub const MAX_READAHEAD_BYTES: u32 = 64 * 1024;
/// Upper bound for the flush merge window; longer holds only delay writes.
pub const MAX_FLUSH_MERGE_TTL: Duration = Duration::from_secs(60);
