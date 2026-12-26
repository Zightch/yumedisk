use std::sync::Arc;

use backend_rust::Media;

use super::types::AppResult;

pub(super) fn mib_to_bytes(size_mib: u64) -> AppResult<u64> {
    if size_mib == 0 {
        return Err("disk size mib must be > 0".to_string());
    }
    size_mib
        .checked_mul(1024 * 1024)
        .ok_or_else(|| "disk-size-overflow".to_string())
}

/// 稠密内存盘；generic 的 `mem` 与 tests 的建盘共用。
pub(crate) fn dense_memory_media(
    size_bytes: u64,
    page_delivery: bool,
) -> AppResult<Arc<dyn Media>> {
    host_media::DenseMemoryMedia::with_page_delivery(size_bytes, page_delivery)
        .map(|media| Arc::new(media) as Arc<dyn Media>)
        .map_err(|error| error.to_string())
}

/// 稀疏内存盘；页按首次写入分配。
pub(crate) fn sparse_memory_media(size_bytes: u64) -> Arc<dyn Media> {
    Arc::new(host_media::SparseMemoryMedia::new(size_bytes))
}
