use std::path::PathBuf;
use std::time::Duration;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum TempBackendKind {
    File,
    Memory,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CacheConfig {
    pub fifo_capacity_blocks: usize,
    pub lru_capacity_blocks: usize,
    pub block_size_bytes: u32,
    pub dirty_scan_interval: Duration,
    pub temp_io_parallelism: usize,
    pub pre_write_slots: usize,
    pub pre_write_ttl: Duration,
    pub temp_backend: TempBackendKind,
    pub temp_slots: usize,
    pub temp_dir: PathBuf,
}

/// Default tuning for a network-disk cache. Both hosts use these values so a
/// network disk behaves the same regardless of which host mounts it.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct NetworkCacheDefaults {
    pub fifo_capacity_blocks: usize,
    pub lru_capacity_blocks: usize,
    pub block_size_bytes: u32,
    pub dirty_scan_interval: Duration,
    pub temp_io_parallelism: usize,
    pub temp_slots: usize,
    pub pre_write_slots: usize,
    pub pre_write_ttl: Duration,
}

impl Default for NetworkCacheDefaults {
    fn default() -> Self {
        Self {
            fifo_capacity_blocks: 1536,
            lru_capacity_blocks: 768,
            block_size_bytes: 32 * 1024,
            dirty_scan_interval: Duration::from_millis(50),
            temp_io_parallelism: 64,
            temp_slots: 384,
            pre_write_slots: 768,
            pre_write_ttl: Duration::from_secs(3),
        }
    }
}

/// Maximum time a network media waits for cache quiescence on close.
pub const NETWORK_QUIESCE_TIMEOUT: Duration = Duration::from_secs(5);
/// Directory name under the host temp root for network cache files.
pub const NETWORK_TEMP_ROOT_NAME: &str = "yumedisk-network-media";
