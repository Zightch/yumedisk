use std::time::Duration;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CacheConfig {
    pub fifo_capacity_blocks: usize,
    pub lru_capacity_blocks: usize,
    pub block_size_bytes: u32,
    pub dirty_scan_interval: Duration,
    /// 只决定后台写线程数。所有读写共享 4 个后端执行许可。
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

impl Default for CacheConfig {
    fn default() -> Self {
        Self {
            fifo_capacity_blocks: 1536 * 8,
            lru_capacity_blocks: 768 * 8,
            block_size_bytes: 4 * 1024,
            dirty_scan_interval: Duration::from_millis(100),
            flush_io_parallelism: 4,
            flush_merge_ttl: Duration::from_secs(3),
            flush_pending_limit_bytes: 64 * 1024 * 1024,
            flush_batch_max_bytes: 4 * 1024 * 1024,
            readahead_bytes: 32 * 1024,
            large_read_bypass_bytes: 64 * 1024,
            large_write_bypass_bytes: 64 * 1024,
        }
    }
}

const MIN_INTERVAL: Duration = Duration::from_millis(100);
const MAX_FLUSH_MERGE_TTL: Duration = Duration::from_secs(60);
const MAX_READAHEAD_BYTES: u32 = 64 * 1024;

impl CacheConfig {
    /// 返回实际生效的参数；构造前和宿主配置预览共用这一套规则。
    pub fn normalized(mut self) -> Result<Self, crate::CacheError> {
        if self.block_size_bytes == 0 {
            return Err(crate::CacheError::InvalidConfig(
                "block_size_bytes must be greater than 0",
            ));
        }
        if self.fifo_capacity_blocks == 0 {
            return Err(crate::CacheError::InvalidConfig(
                "fifo_capacity_blocks must be greater than 0",
            ));
        }
        if self.lru_capacity_blocks == 0 {
            return Err(crate::CacheError::InvalidConfig(
                "lru_capacity_blocks must be greater than 0",
            ));
        }
        if self.flush_io_parallelism == 0 {
            return Err(crate::CacheError::InvalidConfig(
                "flush_io_parallelism must be greater than 0",
            ));
        }
        if self.flush_pending_limit_bytes == 0 {
            return Err(crate::CacheError::InvalidConfig(
                "flush_pending_limit_bytes must be greater than 0",
            ));
        }
        if self.flush_batch_max_bytes == 0 {
            return Err(crate::CacheError::InvalidConfig(
                "flush_batch_max_bytes must be greater than 0",
            ));
        }
        self.dirty_scan_interval = self.dirty_scan_interval.max(MIN_INTERVAL);
        self.flush_merge_ttl = self
            .flush_merge_ttl
            .clamp(MIN_INTERVAL, MAX_FLUSH_MERGE_TTL);
        if self.readahead_bytes != 0 {
            self.readahead_bytes = self
                .readahead_bytes
                .max(self.block_size_bytes)
                .min(MAX_READAHEAD_BYTES);
        }
        Ok(self)
    }
}
