//! Media implementations shared by the rust-cli and tauri hosts.
//!
//! The crate owns the only `Media` implementations for network disks and raw
//! files. Hosts supply their diagnostic sink through `MediaDiagnostics`; they
//! keep no adapter logic of their own.

mod network_media;
mod raw_file_media;

pub use network_media::MediaDiagnostics;
pub use network_media::NetworkCacheDefaults;
pub use network_media::NetworkMedia;
pub use network_media::NoMediaDiagnostics;
pub use raw_file_media::RawFileMedia;
pub use raw_file_media::RawFileMediaError;
