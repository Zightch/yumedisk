//! compact 组件版本：一个版本是一整套系统，包含码表、编解码、分类和策略。
//!
//! 版本 `0` 只有 raw/solid；版本 `1` 是当前按长度试 zstd 的线上基线。
//! 版本 `2` 由这一轮 compact 优化定稿后再加入，发布后不可修改。

use crate::codec::{Codec, CodecContext, Encoded};
use crate::error::CompactError;
use crate::wire::{CODEC_RAW, CODEC_SOLID_BYTE, CODEC_ZSTD_1, CODEC_ZSTD_3};

pub const VERSION_RAW: u16 = 0;
pub const VERSION_V1: u16 = 1;
pub const MAX_VERSION_COUNT: usize = 64;

/// 当前构建支持的版本集。版本 2 定稿后才加入。
pub fn supported_versions() -> &'static [u16] {
    &[VERSION_RAW, VERSION_V1]
}

/// 版本集必须非空、最多 64 个、升序去重，并包含版本 0。
pub fn validate_versions(versions: &[u16]) -> bool {
    if versions.is_empty() || versions.len() > MAX_VERSION_COUNT {
        return false;
    }
    if versions[0] != VERSION_RAW {
        return false;
    }
    versions.windows(2).all(|pair| pair[0] < pair[1])
}

/// 两个集合里大于 0 的最大公共版本。
pub fn highest_common(client: &[u16], server: &[u16]) -> Option<u16> {
    client
        .iter()
        .copied()
        .filter(|version| *version > VERSION_RAW && server.contains(version))
        .max()
}

/// 绑定一个 compact 版本的编码器和解码器。一个 session 持有一个。
pub struct CompactContext {
    version: u16,
    codec: CodecContext,
}

impl CompactContext {
    pub fn for_version(version: u16) -> Result<Self, CompactError> {
        match version {
            VERSION_RAW | VERSION_V1 => {}
            other => return Err(CompactError::UnsupportedVersion(other)),
        }
        Ok(Self {
            version,
            codec: CodecContext::new()?,
        })
    }

    pub fn version(&self) -> u16 {
        self.version
    }

    /// 按版本策略选择压缩码；版本 0 只产生 raw/solid，版本 1 按长度试 zstd。
    pub fn encode(&mut self, input: &[u8]) -> Result<Encoded, CompactError> {
        if input.is_empty() {
            return Ok(Encoded {
                code: CODEC_RAW,
                body: Vec::new(),
            });
        }
        if is_solid_byte(input) {
            return Ok(Encoded {
                code: CODEC_SOLID_BYTE,
                body: vec![input[0]],
            });
        }
        if self.version == VERSION_RAW {
            return Ok(Encoded {
                code: CODEC_RAW,
                body: input.to_vec(),
            });
        }

        let codec = match input.len() {
            0..=1023 => Codec::Raw,
            1024..=4095 => Codec::Zstd1,
            _ => Codec::Zstd3,
        };
        if codec == Codec::Raw {
            return Ok(Encoded {
                code: CODEC_RAW,
                body: input.to_vec(),
            });
        }
        self.codec.encode_with_fallback(codec, input)
    }

    /// 只接受当前版本声明的码；版本 0 拒绝 1/2/3/4。
    pub fn decode(
        &mut self,
        code: u8,
        body: &[u8],
        expected_len: usize,
    ) -> Result<Vec<u8>, CompactError> {
        let allowed = match self.version {
            VERSION_RAW => matches!(code, CODEC_RAW | CODEC_SOLID_BYTE),
            VERSION_V1 => matches!(
                code,
                CODEC_RAW | CODEC_ZSTD_1 | CODEC_ZSTD_3 | CODEC_SOLID_BYTE
            ),
            _ => false,
        };
        if !allowed {
            return Err(CompactError::UnknownCodec(code));
        }
        self.codec.decode(code, body, expected_len)
    }
}

fn is_solid_byte(input: &[u8]) -> bool {
    let Some(first) = input.first() else {
        return false;
    };
    input.iter().all(|value| value == first)
}

#[cfg(test)]
mod tests {
    use super::{
        CompactContext, VERSION_RAW, VERSION_V1, highest_common, supported_versions,
        validate_versions,
    };
    use crate::CompactError;
    use crate::wire::{CODEC_RAW, CODEC_SOLID_BYTE, CODEC_ZSTD_1, CODEC_ZSTD_3};

    #[test]
    fn supported_versions_are_raw_and_v1() {
        assert_eq!(supported_versions(), &[VERSION_RAW, VERSION_V1]);
    }

    #[test]
    fn validate_versions_accepts_sorted_sets_with_raw() {
        for versions in [&[0u16][..], &[0, 1], &[0, 1, 2, 3]] {
            assert!(validate_versions(versions), "{versions:?}");
        }
        for versions in [&[][..], &[1][..], &[1, 0][..], &[0, 0][..], &[0, 2, 1][..]] {
            assert!(!validate_versions(versions), "{versions:?}");
        }
    }

    #[test]
    fn highest_common_skips_raw_and_reports_no_positive_overlap() {
        assert_eq!(highest_common(&[0, 1, 2, 3], &[0, 2, 3, 4]), Some(3));
        assert_eq!(highest_common(&[0, 1], &[0, 2]), None);
        assert_eq!(highest_common(&[0], &[0]), None);
        assert_eq!(highest_common(&[0, 1, 2], &[0]), None);
        assert_eq!(highest_common(&[0], &[0, 2, 3, 4]), None);
    }

    #[test]
    fn version_raw_only_emits_raw_and_solid() {
        let mut context = CompactContext::for_version(VERSION_RAW).expect("v0");
        let encoded = context.encode(b"hello").expect("encode");
        assert_eq!(encoded.code, CODEC_RAW);
        assert_eq!(encoded.body, b"hello");

        let solid = vec![0xCCu8; 4096];
        let encoded = context.encode(&solid).expect("encode solid");
        assert_eq!(encoded.code, CODEC_SOLID_BYTE);
        assert_eq!(encoded.body, vec![0xCC]);
        assert_eq!(
            context
                .decode(CODEC_SOLID_BYTE, &[0xCC], solid.len())
                .expect("decode solid"),
            solid
        );
        assert!(matches!(
            context.decode(CODEC_ZSTD_1, &[1, 2, 3], 4),
            Err(CompactError::UnknownCodec(CODEC_ZSTD_1))
        ));
    }

    #[test]
    fn version_v1_uses_by_length_zstd() {
        let mut context = CompactContext::for_version(VERSION_V1).expect("v1");
        let small = b"ABCDEFGH".repeat(256);
        let encoded = context.encode(&small).expect("encode small");
        assert_eq!(encoded.code, CODEC_ZSTD_1);
        assert_eq!(
            context
                .decode(encoded.code, &encoded.body, small.len())
                .expect("decode small"),
            small
        );

        let large = b"ABCDEFGH".repeat(1024);
        let encoded = context.encode(&large).expect("encode large");
        assert_eq!(encoded.code, CODEC_ZSTD_3);
        assert_eq!(
            context
                .decode(encoded.code, &encoded.body, large.len())
                .expect("decode large"),
            large
        );
    }

    #[test]
    fn version_two_is_not_supported() {
        assert!(matches!(
            CompactContext::for_version(2),
            Err(CompactError::UnsupportedVersion(2))
        ));
    }
}
