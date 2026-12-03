//! compact 组件版本：一个版本是一整套系统，包含码表、编解码、分类和策略。
//!
//! 版本 `0` 是端点原生的 raw/solid 基线，`compact` 不提供它的 Context；
//! 版本 `1` 是当前按长度试 zstd 的线上基线。
//! 版本 `2` 是 cache 关闭时的套件，版本 `3` 是 cache 打开时的套件；两版
//! 解码完全等价，线上 body 格式相同，唯一差异是发送端是否应用 4 KiB raw
//! 策略。协商号 2、3 必须保留：仍宣告这些版本的旧端点依赖它们，删除协商号
//! 属于协议升级，必须单独进行。`0` raw / `255` solid 全局固定。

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
pub const VERSION_V3: u16 = 3;

/// 版本 2 的 4 KiB raw 门限：与静态表 1 Gbps 列的边界对齐。
pub const V2_RAW_GBPS_THRESHOLD: f64 = 0.3162;
pub const MAX_VERSION_COUNT: usize = 64;

/// compact 实现的版本集。版本 0 由端点原生实现，不在这里。
pub fn supported_versions() -> &'static [u16] {
    &[VERSION_V1, VERSION_V2, VERSION_V3]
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
        if version != VERSION_V1 && version != VERSION_V2 && version != VERSION_V3 {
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

    /// 按版本策略选择压缩码。版本 1 按长度试 zstd；版本 2/3 用冻结静态表
    /// 和特征档，必要时先做 delta-u32 / shuffle16 变换。
    pub fn encode(&mut self, input: &[u8]) -> Result<Encoded, CompactError> {
        self.encode_with_bandwidth(input, None)
    }

    /// 版本 2 可以用发送端的带宽估计（Gbps）选静态表列；`None` 表示未知。
    pub fn encode_with_bandwidth(
        &mut self,
        input: &[u8],
        gbps: Option<f64>,
    ) -> Result<Encoded, CompactError> {
        match self.version {
            VERSION_V2 => return self.encode_static_table(input, gbps, true),
            VERSION_V3 => return self.encode_static_table(input, gbps, false),
            _ => {}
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

    /// 版本 2/3 的共同实现。
    ///
    /// `raw_escape` 为 true 时启用 cache 关的 4 KiB raw 策略（版本 2）；
    /// 为 false 时由缓存吸收延迟，完全按冻结静态表选码（版本 3）。两版解码
    /// 等价，差异只在发送端，所以协商号 2、3 都必须保留；删除协商号属于
    /// 协议升级，需单独进行。
    fn encode_static_table(
        &mut self,
        input: &[u8],
        gbps: Option<f64>,
        raw_escape: bool,
    ) -> Result<Encoded, CompactError> {
        // cache 关的延迟保护：高带宽链路上 4 KiB 窗口直接发 raw，把压缩留给
        // 32/64 KiB 块。阈值与静态表 1 Gbps 列的边界（0.3162）对齐。
        if raw_escape
            && !input.is_empty()
            && !is_solid_byte(input)
            && gbps.is_some_and(|gbps| gbps >= V2_RAW_GBPS_THRESHOLD)
            && input.len() <= 8192
        {
            return Ok(Encoded {
                code: CODEC_RAW,
                body: input.to_vec(),
            });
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
        let payload = classify(input);
        let feature = feature_class_of(input);
        // 数据面一次只看一个窗口，没有 B_hat；用最小最大后悔列。
        let code = static_code(payload, feature, input.len(), gbps);
        if code == Codec::SolidByte {
            return Ok(Encoded {
                code: CODEC_SOLID_BYTE,
                body: vec![input[0]],
            });
        }
        // 变换候选先于 raw 兜底：表按 “zstd 级别” 选的 raw 不代表
        // delta-u32 / shuffle16 也不划算（表窗口上差几个数量级）。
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
        if code == Codec::Raw {
            return Ok(Encoded {
                code: CODEC_RAW,
                body: input.to_vec(),
            });
        }
        match self.codec.encode_with_fallback(code, input) {
            Ok(encoded) if encoded.body.len() < input.len() => Ok(encoded),
            _ => Ok(Encoded {
                code: CODEC_RAW,
                body: input.to_vec(),
            }),
        }
    }

    /// 只接受该版本声明的码。版本 1 是 0/1/2/255，版本 2/3 另加 3/5/6。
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
        if self.version == VERSION_V2 || self.version == VERSION_V3 {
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
        CompactContext, VERSION_RAW, VERSION_V1, VERSION_V2, VERSION_V3, highest_common,
        supported_versions, validate_versions,
    };
    use crate::CompactError;
    use crate::wire::{CODEC_RAW, CODEC_SOLID_BYTE, CODEC_ZSTD_1, CODEC_ZSTD_3};

    #[test]
    fn supported_versions_are_v1_v2_and_v3() {
        assert_eq!(supported_versions(), &[VERSION_V1, VERSION_V2, VERSION_V3]);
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
    fn version_two_uses_raw_for_small_windows_at_high_bandwidth() {
        let mut context = CompactContext::for_version(VERSION_V2).expect("context");
        let small: Vec<u8> = (0..1024u32).flat_map(|v| v.to_le_bytes()).collect();
        let encoded = context
            .encode_with_bandwidth(&small, Some(1.0))
            .expect("encode");
        assert_eq!(encoded.code, CODEC_RAW);
        assert_eq!(encoded.body.len(), small.len());

        let encoded = context
            .encode_with_bandwidth(&small, Some(0.4))
            .expect("encode");
        assert_eq!(encoded.code, CODEC_RAW);

        let encoded = context
            .encode_with_bandwidth(&small, Some(0.1))
            .expect("encode");
        assert_ne!(encoded.code, CODEC_RAW);

        let large: Vec<u8> = (0..(61440 / 4) as u32)
            .flat_map(|v| v.to_le_bytes())
            .collect();
        let encoded = context
            .encode_with_bandwidth(&large, Some(1.0))
            .expect("encode");
        assert_ne!(encoded.code, CODEC_RAW);
    }

    #[test]
    fn version_three_keeps_compressing_small_windows_at_high_bandwidth() {
        // sparse|table-cold|4096 在 1 Gbps 列是 zstd-1；v2 的 4 KiB raw 逃生口
        // 会直接发 raw，v3 没有这个逃生口，继续按表选码。
        let mut input = vec![0u8; 4096];
        for index in (0..2048).step_by(4) {
            let value = ((index / 64) * 64) as u32;
            input[index..index + 4].copy_from_slice(&value.to_le_bytes());
        }

        let mut v2 = CompactContext::for_version(VERSION_V2).expect("v2");
        let encoded = v2
            .encode_with_bandwidth(&input, Some(1.0))
            .expect("v2 encode");
        assert_eq!(encoded.code, CODEC_RAW);

        let mut v3 = CompactContext::for_version(VERSION_V3).expect("v3");
        let encoded = v3
            .encode_with_bandwidth(&input, Some(1.0))
            .expect("v3 encode");
        assert_ne!(encoded.code, CODEC_RAW);
        assert!(encoded.body.len() < input.len());
        assert_eq!(
            v3.decode(encoded.code, &encoded.body, input.len())
                .expect("v3 decode"),
            input
        );
    }

    #[test]
    fn version_three_roundtrips_payload_shapes() {
        let mut context = CompactContext::for_version(VERSION_V3).expect("context");
        let inputs: Vec<Vec<u8>> = vec![
            vec![9u8; 8192],
            (0..8192u32).flat_map(|v| v.to_le_bytes()).collect(),
            (0..8192u16).flat_map(|v| v.to_le_bytes()).collect(),
            xorshift_bytes(61440, 0x5eed5eed),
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
    fn version_two_handles_small_writes() {
        let mut context = CompactContext::for_version(VERSION_V2).expect("context");
        for len in [512usize, 1024, 4096, 32768, 61440] {
            let patterns: Vec<Vec<u8>> = vec![
                vec![0u8; len],
                (0..len).map(|i| (i * 37) as u8).collect(),
                (0..len)
                    .map(|i| (((i as u64).wrapping_mul(6364136223846793005u64)) >> 33) as u8)
                    .collect(),
                (0..len)
                    .map(|i| if i % 8 == 0 { (i * 11) as u8 } else { 0x11 })
                    .collect(),
            ];
            for input in patterns {
                let encoded = context.encode(&input).expect("encode");
                let decoded = context
                    .decode(encoded.code, &encoded.body, len)
                    .expect("decode");
                assert_eq!(decoded, input, "len {len} code {}", encoded.code);
            }
        }
    }

    #[test]
    fn decodes_go_version_two_vectors() {
        let mut context = CompactContext::for_version(VERSION_V2).expect("context");
        let boot: Vec<u8> = (0..512u32)
            .map(|i| {
                if i == 510 {
                    0x55
                } else if i == 511 {
                    0xaa
                } else {
                    (i.wrapping_mul(7).wrapping_add(3)) as u8
                }
            })
            .collect();
        let boot_body = hex_bytes(
            "28b52ffd44000001750800241003111f2d3b49576573818f9dabb9c7d5e3f1ff0d1b29374553616f7d8b99a7b5c3d1dfedfb09172533414f5d6b798795a3b1bfcddbe9f70513212f3d4b59677583919fadbbc9d7e5f3010f1d2b39475563717f8d9ba9b7c5d3e1effd0b19273543515f6d7b8997a5b3c1cfddebf9071523313f4d5b69778593a1afbdcbd9e7f5550a18263442505e6c7a8896a4b2c0cedceaf8061422303e4c5a68768492a0aebccad8e6f402101e2c3a48566472808e9caab8c6d4e2f0fe0c1a28364452606e7c8a98a6b4c2d0deecfa08162432404e5c6a788694a2b0beccdae8f60412202e3c4a58667482909eacbac8d6e4f2000e1c2a38465462707e8c9aa8b6c4d2e0eefcaa02541a072a013e00f04176f1acf5",
        );
        let decoded = context.decode(6, &boot_body, 512).expect("boot decode");
        assert_eq!(decoded, boot);

        let counter: Vec<u8> = (0..8192u32).flat_map(|v| v.to_le_bytes()).collect();
        let counter_body = hex_bytes("28b52ffd64007f7500002800000000010154050232f8ff01ed4a67e5");
        let decoded = context
            .decode(5, &counter_body, 32768)
            .expect("counter decode");
        assert_eq!(decoded, counter);
    }

    fn hex_bytes(text: &str) -> Vec<u8> {
        (0..text.len())
            .step_by(2)
            .map(|i| u8::from_str_radix(&text[i..i + 2], 16).expect("hex"))
            .collect()
    }

    #[test]
    fn version_two_rejects_reserved_code_four() {
        // 压缩码 4 是已删除实现留下的空号，v2 仍必须拒绝。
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
    fn version_four_is_not_supported() {
        assert!(matches!(
            CompactContext::for_version(4),
            Err(CompactError::UnsupportedVersion(4))
        ));
    }
}
