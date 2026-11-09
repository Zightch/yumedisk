use std::fmt;

/// 编解码失败的原因。
///
/// 生产路径应把它映射成协议层的 `InvalidBody`；这里保留更细的分类，
/// 便于测试和基准座子区分“数据非法”和“编码器不可用”。
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum CompactError {
    /// 输入超过 [`crate::wire::MAX_RAW_BYTES`]。
    RawTooLarge { len: usize },
    /// 输入为空，不能生成 solid-byte 或压缩载荷。
    EmptyInput,
    /// 输入并非所有字节相同，不能使用 solid-byte。
    NotSolidByte,
    /// 压缩码不在已知范围内。
    UnknownCodec(u8),
    /// compact 组件版本不受当前构建支持。
    UnsupportedVersion(u16),
    /// 压缩后的 body 超过协议允许的最大载荷长度。
    BodyTooLarge { len: usize },
    /// 声明的解压长度非法。
    InvalidExpectedLength { len: usize },
    /// body 长度不足以容纳头部。
    TruncatedBody { need: usize, actual: usize },
    /// 分块格式版本不受支持。
    UnsupportedChunkedVersion(u8),
    /// 分块大小不受支持。
    InvalidChunkSize(u16),
    /// 分块数量与期望长度不一致。
    InvalidChunkCount { declared: u16, expected: u16 },
    /// 分块标志位包含未知位。
    InvalidChunkFlags(u8),
    /// 压缩流损坏或无法解码。
    DecompressFailed,
    /// 解压结果的字节数不符合预期。
    LengthMismatch { expected: usize, actual: usize },
    /// 解压结果超过预期长度，已停止继续解压。
    OutputTooLarge { limit: usize },
    /// 压缩流结束后还有多余字节。
    TrailingBytes { remaining: usize },
    /// 变换要求输入长度是某个步长的整数倍。
    InvalidTransformLength { len: usize, stride: usize },
    /// 压缩器或解压器初始化失败。
    EncoderUnavailable,
}

impl fmt::Display for CompactError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::RawTooLarge { len } => {
                write!(
                    f,
                    "raw payload is {len} bytes, limit is {}",
                    crate::wire::MAX_RAW_BYTES
                )
            }
            Self::EmptyInput => f.write_str("empty input cannot be encoded with this codec"),
            Self::NotSolidByte => f.write_str("input is not made of a single repeated byte"),
            Self::UnknownCodec(code) => write!(f, "unknown compression code {code}"),
            Self::UnsupportedVersion(version) => {
                write!(f, "unsupported compact version {version}")
            }
            Self::BodyTooLarge { len } => {
                write!(
                    f,
                    "encoded body is {len} bytes, limit is {}",
                    crate::wire::MAX_RAW_BYTES
                )
            }
            Self::InvalidExpectedLength { len } => {
                write!(f, "invalid expected length {len}")
            }
            Self::TruncatedBody { need, actual } => {
                write!(f, "body needs {need} bytes, got {actual}")
            }
            Self::UnsupportedChunkedVersion(version) => {
                write!(f, "unsupported chunked-flate version {version}")
            }
            Self::InvalidChunkSize(size) => write!(f, "invalid chunk size {size}"),
            Self::InvalidChunkCount { declared, expected } => {
                write!(f, "chunk count is {declared}, expected {expected}")
            }
            Self::InvalidChunkFlags(flags) => write!(f, "invalid chunk flags 0x{flags:02x}"),
            Self::DecompressFailed => f.write_str("decompression failed"),
            Self::LengthMismatch { expected, actual } => {
                write!(f, "decoded length is {actual}, expected {expected}")
            }
            Self::OutputTooLarge { limit } => {
                write!(f, "decoded output exceeds {limit} bytes")
            }
            Self::TrailingBytes { remaining } => {
                write!(f, "compressed stream has {remaining} trailing bytes")
            }
            Self::InvalidTransformLength { len, stride } => {
                write!(f, "transform needs a multiple of {stride} bytes, got {len}")
            }
            Self::EncoderUnavailable => f.write_str("codec context is unavailable"),
        }
    }
}

impl CompactError {
    /// 稳定的错误类别，用于跨语言一致性向量。
    pub const fn kind_label(&self) -> &'static str {
        match self {
            Self::RawTooLarge { .. } => "raw_too_large",
            Self::EmptyInput => "empty_input",
            Self::NotSolidByte => "not_solid_byte",
            Self::UnknownCodec(_) => "unknown_codec",
            Self::UnsupportedVersion(_) => "unsupported_version",
            Self::BodyTooLarge { .. } => "body_too_large",
            Self::InvalidExpectedLength { .. } => "invalid_expected_length",
            Self::TruncatedBody { .. } => "truncated_body",
            Self::UnsupportedChunkedVersion(_) => "unsupported_chunked_version",
            Self::InvalidChunkSize(_) => "invalid_chunk_size",
            Self::InvalidChunkCount { .. } => "invalid_chunk_count",
            Self::InvalidChunkFlags(_) => "invalid_chunk_flags",
            Self::DecompressFailed => "decompress_failed",
            Self::LengthMismatch { .. } => "length_mismatch",
            Self::OutputTooLarge { .. } => "output_too_large",
            Self::TrailingBytes { .. } => "trailing_bytes",
            Self::InvalidTransformLength { .. } => "invalid_transform_length",
            Self::EncoderUnavailable => "encoder_unavailable",
        }
    }
}

impl std::error::Error for CompactError {}
