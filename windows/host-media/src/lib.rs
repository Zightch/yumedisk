//! Media implementations shared by the rust-cli and tauri hosts.
//!
//! The crate owns the only `Media` implementations for network disks and raw
//! files. Hosts supply their diagnostic sink through `MediaDiagnostics`; they
//! keep no adapter logic of their own.

mod media_bounds;
mod network;
mod raw_file_media;

pub use network::MediaDiagnostics;
pub use network::NetworkCacheDefaults;
pub use network::NetworkMedia;
pub use network::NoMediaDiagnostics;
pub use raw_file_media::RawFileMedia;
pub use raw_file_media::RawFileMediaError;
