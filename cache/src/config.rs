use std::time::Duration;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CacheConfig {
    pub fifo_capacity_blocks: usize,
    pub lru_capacity_blocks: usize,
    pub block_size_bytes: u32,
    pub dirty_scan_interval: Duration,
    pub flush_io_parallelism: usize,
    pub pre_write_slots: usize,
    pub pre_write_ttl: Duration,
    pub readahead_bytes: u32,
    pub large_read_bypass_bytes: u32,
    pub large_write_bypass_bytes: u32,
}

/// Default tuning for a network-disk cache. Both hosts use these values so a
/// network disk behaves the same regardless of which host mounts it.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct NetworkCacheDefaults {
    pub fifo_capacity_blocks: usize,
    pub lru_capacity_blocks: usize,
    pub block_size_bytes: u32,
    pub dirty_scan_interval: Duration,
    pub flush_io_parallelism: usize,
    pub pre_write_slots: usize,
    pub pre_write_ttl: Duration,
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
            dirty_scan_interval: Duration::from_millis(50),
            flush_io_parallelism: 64,
            pre_write_slots: 768 * 8,
            pre_write_ttl: Duration::from_secs(3),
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
