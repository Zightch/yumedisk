use compact::CompactSession;
use network_core::{DiskSession, NetworkClientError};

/// 让已打开的会话收敛到磁盘当前的 cache/压缩档。共享 compact 句柄更新后，
/// 只有目标版本与会话当前版本不同才发起一轮 refresh_compact。
pub fn renegotiate_compact_profile(
    session: &DiskSession,
    compact: &CompactSession,
    cache_enabled: bool,
    compression_enabled: bool,
) -> Result<bool, NetworkClientError> {
    compact.set_cache_enabled(cache_enabled);
    compact.set_compression_enabled(compression_enabled);
    let target = *compact.advertised_versions().last().unwrap_or(&0);
    if session.compact_version() == Some(target) {
        return Ok(false);
    }
    session.refresh_compact().map(|()| true)
}
