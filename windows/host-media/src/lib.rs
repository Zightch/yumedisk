//! Media implementations shared by the rust-cli and tauri hosts.
//!
//! The crate owns the only `Media` implementations for network disks, raw
//! files, dense memory and the locked-only dense variant used for copy-path
//! measurements. Hosts supply their diagnostic sink through
//! `MediaDiagnostics`; they keep no adapter logic of their own.

mod dense_memory_media;
mod media_bounds;
mod network;
mod protogenetic_memory_media;
mod raw_file_media;

pub use dense_memory_media::DenseMemoryMedia;
pub use dense_memory_media::DenseMemoryMediaError;
pub use network::MediaDiagnostics;
pub use network::NetworkCacheDefaults;
pub use network::NetworkMedia;
pub use network::NoMediaDiagnostics;
pub use protogenetic_memory_media::ProtogeneticMemoryMedia;
pub use raw_file_media::RawFileMedia;
pub use raw_file_media::RawFileMediaError;
