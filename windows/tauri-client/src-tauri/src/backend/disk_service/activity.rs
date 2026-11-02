//! Write-activity view of a managed disk.

use backend_rust::ManagedDiskSnapshot;

/// How long "缓存中" stays visible after the last accepted write. The media
/// cache drains as fast as the link allows, so a raw dirty cue flickers on and
/// off during a sustained transfer; holding it briefly turns the badge into a
/// stable "still writing to the remote" indicator.
const WRITE_ACTIVITY_HOLD_MS: u64 = 2_000;

/// True when the backend still holds data for this disk: the media cache is
/// dirty or staged write fragments have not been copied into the media yet.
/// Ejecting with this true can lose data.
pub fn has_unflushed_writes(snapshot: &ManagedDiskSnapshot) -> bool {
    snapshot.cache_busy || snapshot.pending_write_fragments > 0
}

/// True while writes are in flight or landed recently. This is the value the
/// disk card shows as "缓存中".
pub fn is_write_busy(snapshot: &ManagedDiskSnapshot) -> bool {
    if has_unflushed_writes(snapshot) {
        return true;
    }
    snapshot.last_write_activity_ms != 0
        && now_unix_ms().saturating_sub(snapshot.last_write_activity_ms) < WRITE_ACTIVITY_HOLD_MS
}

fn now_unix_ms() -> u64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|value| value.as_millis() as u64)
        .unwrap_or(0)
}
