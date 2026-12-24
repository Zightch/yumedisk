use backend_rust::DiskParams;

/// BackendRust v2 的会话心跳由驱动内部负责；持久化配置与前端 DTO 仍保留该字段。
pub(crate) const DEFAULT_HEARTBEAT_INTERVAL_MS: u32 = 1000;

pub fn query_disk_sector_size_bytes() -> u32 {
    DiskParams::default().sector_size
}
