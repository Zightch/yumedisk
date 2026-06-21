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
