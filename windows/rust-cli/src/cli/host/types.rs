use backend_rust::ManagedDiskEvent;

pub type AppResult<T> = Result<T, String>;

#[derive(Debug, Clone)]
pub struct CreateLocalDiskRequest {
    pub source: CreateLocalDiskSource,
    pub read_only: bool,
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
    ProtogeneticMemorySizeMib(u64),
    SharedMemoryId(u64),
    FilePath(String),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RemoveTargetSelector {
    All,
    One(u32),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RemoveSharedMemorySelector {
    All,
    One(u64),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CreateSharedMemoryResult {
    pub smid: u64,
    pub size_bytes: u64,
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
    pub preserved_smid: Option<u64>,
}
