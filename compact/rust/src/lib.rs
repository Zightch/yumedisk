//! Pure in-memory data-plane compression codec for YumeDisk.
//!
//! The crate implements the shared wire format (compression codes and body
//! layouts), versions 1/2/3 selection strategies, and the thread-safe
//! [`CompactSession`] handle that the application updates and injects into
//! network-core. It does not depend on network-core, cache, configuration
//! files, connections or logging.

#[cfg(feature = "bench")]
pub mod bench;
mod codec;
mod error;
mod policy;
mod session;
mod transform;
mod wire;
mod zstd;

pub use error::{CompactError, ErrorKind, Result};
pub use session::CompactSession;
pub use wire::{
    CODEC_DELTA_U32_ZSTD1, CODEC_RAW, CODEC_SHUFFLE16_ZSTD1, CODEC_SOLID_BYTE, CODEC_ZSTD1,
    CODEC_ZSTD3, CODEC_ZSTD_HIGH, MAX_RAW_BYTES, MAX_VERSION_COUNT, MIN_SAVINGS_BYTES,
    MIN_SAVINGS_PERCENT, SUPPORTED_VERSIONS, VERSION_RAW, VERSION_V1, VERSION_V2, VERSION_V3,
    ZSTD_HIGH_LEVEL, codec_label,
};
