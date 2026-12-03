//! YumeDisk 数据面压缩模块。
//!
//! 这个 crate 只处理内存里的载荷：输入一段字节，输出压缩码和 body，或者反过来。
//! 它不认识 HTTP/TCP、不读配置、不做统计，也不依赖 `network-core` 或 server。
//!
//! 三层结构：
//!
//! - [`wire`]：压缩码和格式常量，Rust 与 Go 共用同一份定义。
//! - [`codec`]：wire format 的编码与解码，包含长度上限和解压输出限制。
//! - [`policy`]：根据载荷类别、长度和档位选择压缩码。
//!
//! 基准座子由 `feature = "bench"` 打开，`network-core` 接入时不需要它。

pub mod codec;
pub mod error;
pub mod policy;
pub mod transform;
pub mod version;
pub mod wire;

#[cfg(feature = "bench")]
pub mod bench;

pub use codec::{Codec, CodecContext, Encoded};
pub use error::CompactError;
pub use policy::{
    AdaptivePolicy, BandwidthEstimator, PayloadClass, Profile, RegionPolicy, classify,
    looks_like_table, select, select_for,
};
pub use version::{
    CompactContext, VERSION_RAW, VERSION_V1, VERSION_V2, VERSION_V3, highest_common,
    supported_versions, validate_versions,
};
