use backend_rust::BackendContext;
use backend_rust::DiskConfig;
use backend_rust::SessionConfig;

/// 自动模式选择稠密内存盘的容量上限；超过该容量的自动模式改用稀疏盘。
pub(crate) const MAX_DENSE_MEMORY_BYTES: u64 = 1024 * 1024 * 1024;

#[derive(Debug, Clone)]
pub struct BackendDefaultsSnapshot {
    pub session_config: SessionConfig,
    pub disk_config_template: DiskConfig,
    pub max_dense_memory_bytes: u64,
}

pub fn query_backend_defaults() -> BackendDefaultsSnapshot {
    BackendDefaultsSnapshot {
        session_config: SessionConfig::default(),
        disk_config_template: DiskConfig::default(),
        max_dense_memory_bytes: MAX_DENSE_MEMORY_BYTES,
    }
}

pub fn query_app_session_config(backend: &BackendContext) -> SessionConfig {
    backend.session_config()
}

pub fn query_disk_sector_size_bytes() -> u32 {
    DiskConfig::default().sector_size
}
