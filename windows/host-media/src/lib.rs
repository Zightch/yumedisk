//! Media implementations shared by the rust-cli and tauri hosts.
//!
//! The crate owns the only `Media` trait and implementations for network
//! disks, raw files, image plugins and memory. Hosts supply their diagnostic
//! sink through `MediaDiagnostics`; they keep no adapter logic of their own.

mod dense_memory_media;
mod file_mapping;
mod media;
mod media_bounds;
mod network;
mod other_fmt_file_media;
mod pagefile_section;
mod raw_file_media;
mod sparse_memory_media;

pub use dense_memory_media::DenseMemoryMedia;
pub use dense_memory_media::DenseMemoryMediaError;
pub use media::AttachedMedia;
pub use media::Media;
pub use media::attach_media;
pub use network::CompactCodec;
pub use network::MediaDiagnostics;
pub use network::CacheConfig;
pub use network::NetworkMedia;
pub use network::NoMediaDiagnostics;
pub use other_fmt_file_media::ImgInstance;
pub use other_fmt_file_media::OtherFmtFileMedia;
pub use other_fmt_file_media::OtherFmtFileMediaError;
pub use raw_file_media::RawFileMedia;
pub use raw_file_media::RawFileMediaError;
pub use sparse_memory_media::SparseMemoryMedia;
