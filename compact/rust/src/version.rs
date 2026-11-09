//! compact 组件版本：一个版本是一整套系统，包含码表、编解码、分类和策略。
//!
//! 版本 `0` 是端点原生的 raw/solid 基线，`compact` 不提供它的 Context；
//! 版本 `1` 是当前按长度试 zstd 的线上基线。版本 `2` 定稿后再加入。
//! `0` raw / `255` solid 全局固定，`1..254` 由每个版本各自维护。

use crate::codec::{Codec, CodecContext, Encoded};
use crate::error::CompactError;
use crate::policy::{classify, feature_class_of, static_code};
use crate::wire::{
    CODEC_DELTA_U32_ZSTD_1, CODEC_RAW, CODEC_SHUFFLE16_ZSTD_1, CODEC_SOLID_BYTE, CODEC_ZSTD_1,
    CODEC_ZSTD_3, CODEC_ZSTD_HIGH,
};

pub const VERSION_RAW: u16 = 0;
pub const VERSION_V1: u16 = 1;
pub const VERSION_V2: u16 = 2;
pub const MAX_VERSION_COUNT: usize = 64;

/// compact 实现的版本集。版本 0 由端点原生实现，不在这里。
pub fn supported_versions() -> &'static [u16] {
    &[VERSION_V1, VERSION_V2]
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
        if version != VERSION_V1 && version != VERSION_V2 {
            return Err(CompactError::UnsupportedVersion(version));
        }
        Ok(Self {
            version,
            codec: CodecContext::new()?,
        })
    }

    pub fn version(&self) -> u16 {
        self.version
    }

    /// 按版本策略选择压缩码。版本 1 按长度试 zstd；版本 2 用冻结静态表和
    /// 特征档，必要时先做 delta-u32 / shuffle16 变换。
    pub fn encode(&mut self, input: &[u8]) -> Result<Encoded, CompactError> {
        if self.version == VERSION_V2 {
            return self.encode_v2(input);
        }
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

    fn encode_v2(&mut self, input: &[u8]) -> Result<Encoded, CompactError> {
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
        let payload = classify(input);
        let feature = feature_class_of(input);
        // 数据面一次只看一个窗口，没有 B_hat；用最小最大后悔列。
        let code = static_code(payload, feature, input.len(), None);
        if code == Codec::SolidByte {
            return Ok(Encoded {
                code: CODEC_SOLID_BYTE,
                body: vec![input[0]],
            });
        }
        if code == Codec::Raw {
            return Ok(Encoded {
                code: CODEC_RAW,
                body: input.to_vec(),
            });
        }
        let transform = if feature.label().starts_with("table-") {
            Some(Codec::DeltaU32Zstd1)
        } else if feature.label().starts_with("audio-") {
            Some(Codec::Shuffle16Zstd1)
        } else {
            None
        };
        if let Some(transform) = transform {
            if let Ok(encoded) = self.codec.encode_with_fallback(transform, input) {
                if encoded.body.len() < input.len() {
                    return Ok(encoded);
                }
            }
        }
        match self.codec.encode_with_fallback(code, input) {
            Ok(encoded) if encoded.body.len() < input.len() => Ok(encoded),
            _ => Ok(Encoded {
                code: CODEC_RAW,
                body: input.to_vec(),
            }),
        }
    }

    /// 只接受该版本声明的码。版本 1 是 0/1/2/255，版本 2 另加 3/5/6。
    pub fn decode(
        &mut self,
        code: u8,
        body: &[u8],
        expected_len: usize,
    ) -> Result<Vec<u8>, CompactError> {
        let mut allowed = matches!(
            code,
            CODEC_RAW | CODEC_ZSTD_1 | CODEC_ZSTD_3 | CODEC_SOLID_BYTE
        );
        if self.version == VERSION_V2 {
            allowed = allowed
                || matches!(
                    code,
                    CODEC_ZSTD_HIGH | CODEC_DELTA_U32_ZSTD_1 | CODEC_SHUFFLE16_ZSTD_1
                );
        }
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
        CompactContext, VERSION_RAW, VERSION_V1, VERSION_V2, highest_common, supported_versions,
        validate_versions,
    };
    use crate::CompactError;
    use crate::wire::{CODEC_RAW, CODEC_SOLID_BYTE, CODEC_ZSTD_1, CODEC_ZSTD_3};

    #[test]
    fn supported_versions_are_v1_and_v2() {
        assert_eq!(supported_versions(), &[VERSION_V1, VERSION_V2]);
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
    fn version_raw_stays_native_on_the_endpoint() {
        assert!(matches!(
            CompactContext::for_version(VERSION_RAW),
            Err(CompactError::UnsupportedVersion(VERSION_RAW))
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
            context.decode(3, &[0], large.len()),
            Err(CompactError::UnknownCodec(3))
        ));
    }

    #[test]
    fn version_two_roundtrips_payload_shapes() {
        let mut context = CompactContext::for_version(VERSION_V2).expect("context");
        let inputs: Vec<Vec<u8>> = vec![
            vec![7u8; 8192],
            (0..8192u32).flat_map(|v| v.to_le_bytes()).collect(),
            (0..8192u16).flat_map(|v| v.to_le_bytes()).collect(),
            xorshift_bytes(61440, 0x5eed5eed),
            b"2026-11-09 trace replay text payload
"
            .repeat(200),
        ];
        for input in inputs {
            let encoded = context.encode(&input).expect("encode");
            if encoded.code != CODEC_RAW && encoded.code != CODEC_SOLID_BYTE {
                assert!(encoded.body.len() < input.len(), "code {}", encoded.code);
            }
            let decoded = context
                .decode(encoded.code, &encoded.body, input.len())
                .expect("decode");
            assert_eq!(decoded, input);
        }
    }

    #[test]
    fn version_two_rejects_chunked_flate() {
        let mut context = CompactContext::for_version(VERSION_V2).expect("context");
        assert!(matches!(
            context.decode(4, &[1, 2, 3], 4096),
            Err(CompactError::UnknownCodec(4))
        ));
    }

    #[test]
    fn version_one_rejects_transform_codes() {
        let mut context = CompactContext::for_version(VERSION_V1).expect("context");
        for code in [5u8, 6] {
            assert!(matches!(
                context.decode(code, &[1, 2, 3], 4096),
                Err(CompactError::UnknownCodec(_))
            ));
        }
    }

    fn xorshift_bytes(len: usize, mut state: u64) -> Vec<u8> {
        let mut output = Vec::with_capacity(len);
        while output.len() < len {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            output.extend_from_slice(&state.to_le_bytes());
        }
        output.truncate(len);
        output
    }

    #[test]
    fn version_three_is_not_supported() {
        assert!(matches!(
            CompactContext::for_version(3),
            Err(CompactError::UnsupportedVersion(3))
        ));
    }
}
