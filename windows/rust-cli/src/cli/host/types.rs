use backend_rust::ManagedDiskEvent;

pub type AppResult<T> = Result<T, String>;

#[derive(Debug, Clone)]
pub struct CreateLocalDiskRequest {
    pub source: CreateLocalDiskSource,
    pub read_only: bool,
    /// 稠密内存盘是否把页文件支撑的 section 交给微端口（默认 true）。
    /// 文件盘忽略这个字段；`page=false` 时内存盘退回槽路径。
    pub page_delivery: bool,
    /// 稀疏内存盘：页按首次写入分配，`page_delivery` 对它无效。
    pub sparse: bool,
    pub read_split_bytes: u32,
    /// Overrides DiskConfig::queue_depth; None keeps the default.
    pub queue_depth: Option<u32>,
    /// Overrides DiskConfig::read_worker_count; None keeps the default.
    pub read_worker_count: Option<u16>,
    pub target_id: Option<u32>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum CreateLocalDiskSource {
    SizeMib(u64),
    FilePath(String),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RemoveTargetSelector {
    All,
    One(u32),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct NetworkMountResult {
    pub target_id: u32,
    pub server_url: String,
    pub disk_id: String,
    pub session_id: u64,
    pub disk_size_bytes: u64,
    pub read_only: bool,
    pub cache_enabled: bool,
    pub reconnect_enabled: bool,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HostManagedDiskEvent {
    pub event: ManagedDiskEvent,
}
