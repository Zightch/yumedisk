//! Network-backed media assembly.
//!
//! The submodules own one concern each:
//! - `diagnostics`: host sink trait, invalidation dispatch, cache failure records
//! - `adopted`: staged write queue and its per-disk worker
//! - `cache_io`: the `ByteIo` adapter over `DiskSession` and error mapping
//! - `media`: the `Media` object, its lifecycle and release ordering
//!
//! This module only wires the public surface.

mod adopted;
mod cache_io;
mod compact_codec;
mod diagnostics;
mod media;

pub use cache::CacheConfig;

const CACHE_QUIESCE_TIMEOUT: std::time::Duration = std::time::Duration::from_secs(5);

pub use compact_codec::CompactCodec;
pub use diagnostics::MediaDiagnostics;
pub use diagnostics::NoMediaDiagnostics;
pub use media::NetworkMedia;
