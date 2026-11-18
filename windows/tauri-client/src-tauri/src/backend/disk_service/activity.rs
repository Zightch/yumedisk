//! Write-activity view of a managed disk.

use backend_rust::ManagedDiskSnapshot;

/// True when the backend still holds data for this disk: the media cache is
/// dirty or staged write fragments have not been copied into the media yet.
/// Ejecting with this true can lose data.
pub fn has_unflushed_writes(snapshot: &ManagedDiskSnapshot) -> bool {
    snapshot.cache_busy || snapshot.pending_write_fragments > 0
}

/// True while unflushed data is left. This is the value the disk card shows as
/// "缓存中". 不能叠加“最近写过”的保持窗口：徽标必须和真实脏数据一致，
/// 否则最后一笔 flush 完成后它会继续亮一段时间。闪烁交给 UI 处理。
pub fn is_write_busy(snapshot: &ManagedDiskSnapshot) -> bool {
    has_unflushed_writes(snapshot)
}
