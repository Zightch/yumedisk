#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct CacheDiagnosticSnapshot {
    pub cache_alive: bool,
    pub state_available: bool,
    pub dirty_block_count: u64,
    pub flush_pending_range_count: u64,
    pub flush_inflight_range_count: u64,
    pub flush_pending_bytes: u64,
    pub flush_inflight_bytes: u64,
    /// pending 的字节上限；`flush_pending_bytes` 接近它时提交会开始阻塞。
    pub flush_pending_limit_bytes: u64,
    /// 最老 pending 范围已经等了多久。
    pub flush_oldest_pending_age_micros: u64,
    /// 已经到期（`due_at <= now`）、等待派发的 pending 范围数。
    pub flush_due_range_count: u64,
    pub force_flush_requested: bool,
    pub stop_requested: bool,
    pub job_queues_available: bool,
    pub exec_queue_depth: u64,
    pub send_queue_depth: u64,
    pub oldest_exec_job_age_micros: u64,
    pub oldest_send_job_age_micros: u64,
    pub heavy_io_available: bool,
    pub heavy_io_global_in_flight: u64,
    pub heavy_io_right_in_flight: u64,
}
