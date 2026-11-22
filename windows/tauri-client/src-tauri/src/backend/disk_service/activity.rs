//! Write-activity view of a managed disk.

use backend_rust::ManagedDiskSnapshot;

/// True when the backend still holds data for this disk: the media cache is
/// dirty or staged write fragments have not been copied into the media yet.
/// Ejecting or exiting with this true can lose data.
pub fn has_unflushed_writes(snapshot: &ManagedDiskSnapshot) -> bool {
    snapshot.cache_busy || snapshot.pending_write_fragments > 0
}

/// True when the media cache itself holds data for this disk. Staged backend
/// fragments are not cache and must not raise the "缓存中" badge: with the cache
/// disabled the media has no cache at all, even though every write is still
/// staged before the commit thread copies it to the media.
pub fn cache_dirty(snapshot: &ManagedDiskSnapshot) -> bool {
    snapshot.cache_busy
}
