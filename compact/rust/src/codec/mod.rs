mod chunked;
mod flate_codec;
pub(crate) mod solid;
mod zstd_codec;

use crate::error::CompactError;
use crate::wire::{
    CHUNKED_FLATE_DEFAULT_CHUNK_SIZE, CODEC_CHUNKED_FLATE, CODEC_DELTA_U32_ZSTD_1, CODEC_RAW,
    CODEC_SHUFFLE16_ZSTD_1, CODEC_SOLID_BYTE, CODEC_ZSTD_1, CODEC_ZSTD_3, CODEC_ZSTD_HIGH,
    MAX_RAW_BYTES, ZSTD_HIGH_LEVEL, codec_label, meets_savings_floor,
};

use crate::transform::{delta_u32, shuffle16, undelta_u32, unshuffle16};

use flate_codec::FlateContext;
use zstd_codec::ZstdContext;

/// 数据面可选的压缩方式。
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Codec {
    Raw,
    Zstd1,
    Zstd3,
    ZstdHigh,
    ChunkedFlate,
    DeltaU32Zstd1,
    Shuffle16Zstd1,
    SolidByte,
}

impl Codec {
    pub const ALL: [Codec; 8] = [
        Codec::Raw,
        Codec::Zstd1,
        Codec::Zstd3,
        Codec::ZstdHigh,
        Codec::ChunkedFlate,
        Codec::DeltaU32Zstd1,
        Codec::Shuffle16Zstd1,
        Codec::SolidByte,
    ];

    pub const fn code(self) -> u8 {
        match self {
            Self::Raw => CODEC_RAW,
            Self::Zstd1 => CODEC_ZSTD_1,
            Self::Zstd3 => CODEC_ZSTD_3,
            Self::ZstdHigh => CODEC_ZSTD_HIGH,
            Self::ChunkedFlate => CODEC_CHUNKED_FLATE,
            Self::DeltaU32Zstd1 => CODEC_DELTA_U32_ZSTD_1,
            Self::Shuffle16Zstd1 => CODEC_SHUFFLE16_ZSTD_1,
            Self::SolidByte => CODEC_SOLID_BYTE,
        }
    }

    pub const fn from_code(code: u8) -> Option<Self> {
        match code {
            CODEC_RAW => Some(Self::Raw),
            CODEC_ZSTD_1 => Some(Self::Zstd1),
            CODEC_ZSTD_3 => Some(Self::Zstd3),
            CODEC_ZSTD_HIGH => Some(Self::ZstdHigh),
            CODEC_CHUNKED_FLATE => Some(Self::ChunkedFlate),
            CODEC_DELTA_U32_ZSTD_1 => Some(Self::DeltaU32Zstd1),
            CODEC_SHUFFLE16_ZSTD_1 => Some(Self::Shuffle16Zstd1),
            CODEC_SOLID_BYTE => Some(Self::SolidByte),
            _ => None,
        }
    }

    pub fn label(self) -> &'static str {
        codec_label(self.code()).expect("every Codec has a label")
    }
}

/// 一次编码的结果：压缩码和 body。
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Encoded {
    pub code: u8,
    pub body: Vec<u8>,
}

impl Encoded {
    pub fn wire_len(&self) -> usize {
        self.body.len()
    }
}

/// 可复用的编解码上下文。
///
/// 内部持有 zstd 压缩器和 deflate 流状态。单线程使用；并发场景按线程或按连接
/// 各持有一个，避免每次请求重新初始化压缩器。
pub struct CodecContext {
    zstd: ZstdContext,
    flate: FlateContext,
}

impl CodecContext {
    pub fn new() -> Result<Self, CompactError> {
        Ok(Self {
            zstd: ZstdContext::new()?,
            flate: FlateContext::new(),
        })
    }

    /// 按指定压缩码编码，不应用收益阈值，也不自动回退。
    ///
    /// 基准座子用这个入口测量每个候选的真实 body 大小；生产路径用
    /// [`Self::encode_with_fallback`]。
    pub fn encode(&mut self, codec: Codec, input: &[u8]) -> Result<Encoded, CompactError> {
        if input.len() > MAX_RAW_BYTES {
            return Err(CompactError::RawTooLarge { len: input.len() });
        }
        let body = match codec {
            Codec::Raw => input.to_vec(),
            Codec::Zstd1 => self.zstd.encode(1, input)?,
            Codec::Zstd3 => self.zstd.encode(3, input)?,
            Codec::ZstdHigh => self.zstd.encode(ZSTD_HIGH_LEVEL, input)?,
            Codec::ChunkedFlate => {
                return self.encode_chunked(input, CHUNKED_FLATE_DEFAULT_CHUNK_SIZE);
            }
            Codec::DeltaU32Zstd1 => {
                let transformed = delta_u32(input)?;
                self.zstd.encode(1, &transformed)?
            }
            Codec::Shuffle16Zstd1 => {
                let transformed = shuffle16(input)?;
                self.zstd.encode(1, &transformed)?
            }
            Codec::SolidByte => solid::encode(input)?,
        };
        self.finish_encoded(codec, body)
    }

    /// 按指定的块大小编码 chunked-flate。
    pub fn encode_chunked(
        &mut self,
        input: &[u8],
        chunk_size: usize,
    ) -> Result<Encoded, CompactError> {
        if input.len() > MAX_RAW_BYTES {
            return Err(CompactError::RawTooLarge { len: input.len() });
        }
        let body = chunked::encode(&mut self.flate, input, chunk_size)?;
        self.finish_encoded(Codec::ChunkedFlate, body)
    }

    fn finish_encoded(&self, codec: Codec, body: Vec<u8>) -> Result<Encoded, CompactError> {
        if body.len() > MAX_RAW_BYTES {
            return Err(CompactError::BodyTooLarge { len: body.len() });
        }
        Ok(Encoded {
            code: codec.code(),
            body,
        })
    }

    /// 编码指定的压缩码；压缩没有达到最小收益时回退到 raw。
    ///
    /// solid-byte 和 raw 不参与收益比较。
    pub fn encode_with_fallback(
        &mut self,
        codec: Codec,
        input: &[u8],
    ) -> Result<Encoded, CompactError> {
        if input.len() > MAX_RAW_BYTES {
            return Err(CompactError::RawTooLarge { len: input.len() });
        }
        if matches!(codec, Codec::Raw | Codec::SolidByte) {
            return self.encode(codec, input);
        }

        match self.encode(codec, input) {
            Ok(encoded) if meets_savings_floor(input.len(), encoded.body.len()) => Ok(encoded),
            Ok(_) | Err(CompactError::BodyTooLarge { .. }) => self.encode(Codec::Raw, input),
            Err(error) => Err(error),
        }
    }

    /// 解码一帧数据面载荷。
    ///
    /// `expected_len` 来自协议头部，是解压后必须得到的字节数。所有解码路径都
    /// 按这个长度设上限，避免压缩炸弹无限展开。
    pub fn decode(
        &mut self,
        code: u8,
        body: &[u8],
        expected_len: usize,
    ) -> Result<Vec<u8>, CompactError> {
        if expected_len == 0 || expected_len > MAX_RAW_BYTES {
            return Err(CompactError::InvalidExpectedLength { len: expected_len });
        }
        if body.len() > MAX_RAW_BYTES {
            return Err(CompactError::BodyTooLarge { len: body.len() });
        }

        match code {
            CODEC_RAW => {
                if body.len() != expected_len {
                    return Err(CompactError::LengthMismatch {
                        expected: expected_len,
                        actual: body.len(),
                    });
                }
                Ok(body.to_vec())
            }
            CODEC_ZSTD_1 | CODEC_ZSTD_3 | CODEC_ZSTD_HIGH => self.zstd.decode(body, expected_len),
            CODEC_CHUNKED_FLATE => chunked::decode(&mut self.flate, body, expected_len),
            CODEC_DELTA_U32_ZSTD_1 => {
                let decoded = self.zstd.decode(body, expected_len)?;
                undelta_u32(&decoded)
            }
            CODEC_SHUFFLE16_ZSTD_1 => {
                let decoded = self.zstd.decode(body, expected_len)?;
                unshuffle16(&decoded)
            }
            CODEC_SOLID_BYTE => solid::decode(body, expected_len),
            other => Err(CompactError::UnknownCodec(other)),
        }
    }
}
