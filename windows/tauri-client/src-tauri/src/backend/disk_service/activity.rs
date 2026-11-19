//! Write-activity view of a managed disk.

use backend_rust::ManagedDiskSnapshot;

/// True when the backend still holds data for this disk: the media cache is
/// dirty or staged write fragments have not been copied into the media yet.
/// Ejecting with this true can lose data. The disk card shows this value as
/// "缓存中"; it must follow the actual unflushed data, not a recent-write
/// window, so the badge clears as soon as the last write reaches the media.
pub fn has_unflushed_writes(snapshot: &ManagedDiskSnapshot) -> bool {
    snapshot.cache_busy || snapshot.pending_write_fragments > 0
}
