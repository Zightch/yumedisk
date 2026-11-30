//! 数据面压缩码与载荷格式常量。
//!
//! 这些数值直接出现在 YumeDisk `READ_AT` 响应和 `WRITE_AT` 请求的
//! `compress` 字节里。`0`、`1`、`2`、`255` 与现有协议保持一致；
//! `3`、`4` 是本模块新增的扩展码。

/// 不压缩，body 就是原始字节。
pub const CODEC_RAW: u8 = 0;
/// zstd，level 1。
pub const CODEC_ZSTD_1: u8 = 1;
/// zstd，level 3。
pub const CODEC_ZSTD_3: u8 = 2;
/// zstd，level 10。body 是一个完整的 zstd 帧。
pub const CODEC_ZSTD_HIGH: u8 = 3;
/// 分块 raw deflate。body 布局见 `compact/docs/wire-format.md`。
pub const CODEC_CHUNKED_FLATE: u8 = 4;
/// u32 差分后再 zstd-1，只在版本 2/3 使用。
pub const CODEC_DELTA_U32_ZSTD_1: u8 = 5;
/// 16 位字节平面重排后再 zstd-1，只在版本 2/3 使用。
pub const CODEC_SHUFFLE16_ZSTD_1: u8 = 6;
/// 所有字节相同，body 只有一个字节。
pub const CODEC_SOLID_BYTE: u8 = 255;

/// 单个数据面载荷允许的最大原始长度。
pub const MAX_RAW_BYTES: usize = 64 * 1024;

/// 压缩后至少要比原始数据小这么多才算有效。
pub const MIN_SAVINGS_BYTES: usize = 64;
/// 压缩后至少要比原始数据小这么多百分比才算有效。
pub const MIN_SAVINGS_PERCENT: usize = 5;

/// 分块 flate 的格式版本。
pub const CHUNKED_FLATE_VERSION: u8 = 1;
/// 分块 flate 允许的块大小。
pub const CHUNKED_FLATE_CHUNK_SIZES: [usize; 2] = [4 * 1024, 8 * 1024];
/// 分块 flate 的默认块大小。
pub const CHUNKED_FLATE_DEFAULT_CHUNK_SIZE: usize = 8 * 1024;
/// 单个分块头：body 长度 `u16` 加 flags 一字节。
pub const CHUNKED_FLATE_CHUNK_HEADER_BYTES: usize = 3;
/// 分块 body 的固定头：version、chunk_size、chunk_count。
pub const CHUNKED_FLATE_HEADER_BYTES: usize = 5;
/// 分块里表示该块按原始字节保存的标志位。
pub const CHUNK_FLAG_STORED: u8 = 0x01;

/// zstd-high 使用的压缩级别。
pub const ZSTD_HIGH_LEVEL: i32 = 10;

/// 现有协议的最小压缩收益：`max(64 B, 原始长度的 5%)`。
pub fn minimum_savings(raw_len: usize) -> usize {
    let percent = (raw_len * MIN_SAVINGS_PERCENT).div_ceil(100);
    MIN_SAVINGS_BYTES.max(percent)
}

/// 载荷压缩后是否满足最小收益要求。
pub fn meets_savings_floor(raw_len: usize, encoded_len: usize) -> bool {
    let Some(savings) = raw_len.checked_sub(encoded_len) else {
        return false;
    };
    savings >= minimum_savings(raw_len)
}

/// 返回压缩码对应的稳定名称，供日志和基准报告使用。
pub fn codec_label(code: u8) -> Option<&'static str> {
    match code {
        CODEC_RAW => Some("raw"),
        CODEC_ZSTD_1 => Some("zstd-1"),
        CODEC_ZSTD_3 => Some("zstd-3"),
        CODEC_ZSTD_HIGH => Some("zstd-high"),
        CODEC_CHUNKED_FLATE => Some("chunked-flate"),
        CODEC_DELTA_U32_ZSTD_1 => Some("delta-u32+zstd-1"),
        CODEC_SHUFFLE16_ZSTD_1 => Some("shuffle16+zstd-1"),
        CODEC_SOLID_BYTE => Some("solid-byte"),
        _ => None,
    }
}
