//! 按 1 MiB LBA 区域记住“这次试压缩失败了，后面几请求先别试”。
//!
//! [`super::select`] 仍然无状态。有状态的决定只在发送端，解码不依赖它。
//! 同一个 `RegionPolicy` 上，相同的偏移、载荷和编码结果必须得到相同的压缩码。

use std::collections::HashMap;

use crate::codec::Codec;
use crate::wire::meets_savings_floor;

use super::{PayloadClass, Profile, classify, select};

/// 一个区域的大小。调用方传入载荷起始偏移，区域号是 `offset / REGION_BYTES`。
pub const REGION_BYTES: u64 = 1 << 20;

/// 连续失败后最多跳过这么多次试压缩。
pub const BACKOFF_CAP: u32 = 128;

/// 至少这么多个 little-endian `u32` 才做表检测。
const TABLE_MIN_WORDS: usize = 32;

/// 表检测最多看这么多个相邻差分。
const TABLE_MAX_DELTAS: usize = 256;

/// 低于这个长度不试压缩，也不记入区域退避。与现有分档一致。
const MIN_PROBE_LEN: usize = 1024;

#[derive(Debug, Clone, Copy)]
struct RegionState {
    skip_left: u32,
    next_skip: u32,
}

impl RegionState {
    fn fresh() -> Self {
        Self {
            skip_left: 0,
            next_skip: 1,
        }
    }
}

/// 一张盘的区域记忆。调用方按盘各持有一个，不要跨盘复用。
#[derive(Debug, Default)]
pub struct RegionPolicy {
    regions: HashMap<u64, RegionState>,
}

impl RegionPolicy {
    pub fn new() -> Self {
        Self {
            regions: HashMap::new(),
        }
    }

    /// 这个偏移所在区域还要跳过几次试压缩。
    pub fn skip_left(&self, offset: u64) -> u32 {
        self.regions
            .get(&(offset / REGION_BYTES))
            .map(|state| state.skip_left)
            .unwrap_or(0)
    }

    /// 选择这次要发出的压缩码。
    ///
    /// `encode` 最多调用一次，参数是准备尝试的压缩码。返回值是 body 长度。
    /// 调用方应把这次编码结果留住：返回值等于尝试的压缩码时直接发送，
    /// 等于 raw 时丢掉 body、发送原始字节。退避期间不会调用 `encode`。
    pub fn select_with(
        &mut self,
        offset: u64,
        input: &[u8],
        profile: Profile,
        encode: impl FnOnce(Codec, &[u8]) -> usize,
    ) -> Codec {
        if input.is_empty() {
            return Codec::Raw;
        }
        let class = classify(input);
        let region = offset / REGION_BYTES;
        if class == PayloadClass::SolidByte {
            self.regions.remove(&region);
            return Codec::SolidByte;
        }
        if input.len() < MIN_PROBE_LEN {
            return Codec::Raw;
        }

        let table = looks_like_table(input);
        if !table && self.consume_skip(region) {
            return Codec::Raw;
        }

        let codec = if class == PayloadClass::Incompressible {
            // 直方图把机器码、字形、PCM、平滑图像判成不可压。先试 zstd-1，
            // 不在这里升到 zstd-3 或 zstd-high。
            Codec::Zstd1
        } else {
            select(class, input.len(), profile)
        };
        if matches!(codec, Codec::Raw | Codec::SolidByte) {
            return codec;
        }

        let encoded_len = encode(codec, input);
        if meets_savings_floor(input.len(), encoded_len) {
            self.regions.remove(&region);
            return codec;
        }
        if !table {
            self.note_failure(region);
        }
        Codec::Raw
    }

    fn consume_skip(&mut self, region: u64) -> bool {
        let Some(state) = self.regions.get_mut(&region) else {
            return false;
        };
        if state.skip_left == 0 {
            return false;
        }
        state.skip_left -= 1;
        true
    }

    fn note_failure(&mut self, region: u64) {
        let state = self
            .regions
            .entry(region)
            .or_insert_with(RegionState::fresh);
        let skip = state.next_skip;
        state.skip_left = skip;
        state.next_skip = skip.saturating_mul(2).min(BACKOFF_CAP);
    }
}

/// 相邻 little-endian `u32` 的差分是否挤在同一个值上。
///
/// 密集 FAT 链的差分几乎全是 1。klauspost 的快速编码器在这种窗口上过不了收益线，
/// 但 level 10 可以。这种失败不能把整个 1 MiB 区域记成“别再试”。
/// JPEG 和随机字节的差分摊得很开，失败后可以退避。
pub fn looks_like_table(input: &[u8]) -> bool {
    let words = input.len() / 4;
    if words < TABLE_MIN_WORDS {
        return false;
    }
    let deltas_available = words - 1;
    let stride = if deltas_available > TABLE_MAX_DELTAS {
        deltas_available / TABLE_MAX_DELTAS
    } else {
        1
    };
    let mut counts: HashMap<u32, u32> = HashMap::new();
    let mut taken = 0u32;
    let mut index = 0usize;
    while index < deltas_available && taken < TABLE_MAX_DELTAS as u32 {
        let left = read_u32(input, index);
        let right = read_u32(input, index + 1);
        let delta = right.wrapping_sub(left);
        *counts.entry(delta).or_insert(0) += 1;
        taken += 1;
        index += stride;
    }
    let mode = counts.values().copied().max().unwrap_or(0);
    mode * 2 >= taken
}

fn read_u32(input: &[u8], word: usize) -> u32 {
    let start = word * 4;
    u32::from_le_bytes(input[start..start + 4].try_into().expect("word in range"))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::codec::CodecContext;

    fn noise(len: usize) -> Vec<u8> {
        let mut out = vec![0u8; len];
        let mut state = 0x1234_5678u32;
        for byte in &mut out {
            state = state.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
            *byte = (state >> 24) as u8;
        }
        out
    }

    fn counter(len: usize) -> Vec<u8> {
        let mut out = vec![0u8; len];
        for index in 0..(len / 4) {
            let value = 36_793u32.wrapping_add(index as u32);
            out[index * 4..index * 4 + 4].copy_from_slice(&value.to_le_bytes());
        }
        out
    }

    /// 等距采样看起来字节种类很多，整段却几乎是同一个字节。
    fn striped(len: usize) -> Vec<u8> {
        let mut out = vec![0x11u8; len];
        let mut state = 1u32;
        for index in (0..len).step_by(8) {
            state = state.wrapping_mul(1_103_515_245).wrapping_add(12_345);
            let value = (state >> 16) as u8;
            out[index] = if value == 0 { 1 } else { value };
        }
        out
    }

    fn script(policy: &mut RegionPolicy) -> Vec<Codec> {
        let payload = noise(4096);
        let mut choices = Vec::new();
        let steps = [
            (0u64, payload.len()),
            (4096, payload.len()),
            (8192, 100usize),
            (12288, payload.len()),
        ];
        for (offset, encoded_len) in steps {
            choices.push(
                policy.select_with(offset, &payload, Profile::Balanced, move |_, _| encoded_len),
            );
        }
        choices
    }

    #[test]
    fn same_history_picks_the_same_codecs() {
        let mut left = RegionPolicy::new();
        let mut right = RegionPolicy::new();
        assert_eq!(script(&mut left), script(&mut right));
    }

    #[test]
    fn incompressible_failure_backs_off_then_a_success_clears_it() {
        let payload = noise(4096);
        assert!(!looks_like_table(&payload));
        let mut policy = RegionPolicy::new();
        let mut calls = 0u32;
        let first = policy.select_with(0, &payload, Profile::Balanced, |codec, _| {
            assert_eq!(codec, Codec::Zstd1);
            calls += 1;
            payload.len()
        });
        assert_eq!(first, Codec::Raw);
        assert_eq!(calls, 1);
        assert_eq!(policy.skip_left(0), 1);

        let skipped = policy.select_with(4096, &payload, Profile::Balanced, |_, _| {
            calls += 1;
            payload.len()
        });
        assert_eq!(skipped, Codec::Raw);
        assert_eq!(calls, 1);
        assert_eq!(policy.skip_left(0), 0);

        let again = policy.select_with(8192, &payload, Profile::Balanced, |_, _| {
            calls += 1;
            payload.len()
        });
        assert_eq!(again, Codec::Raw);
        assert_eq!(calls, 2);
        assert_eq!(policy.skip_left(0), 2);

        let saved = policy.select_with(1 << 20, &payload, Profile::Balanced, |_, _| 100);
        assert_eq!(saved, Codec::Zstd1);
        assert_eq!(
            policy.skip_left(0),
            2,
            "another region does not clear this one"
        );

        let solid = vec![0x7u8; 4096];
        assert_eq!(
            policy.select_with(0, &solid, Profile::Balanced, |_, _| 1),
            Codec::SolidByte
        );
        assert_eq!(policy.skip_left(0), 0);
    }

    #[test]
    fn table_failure_does_not_arm_backoff() {
        let payload = counter(4096);
        assert!(looks_like_table(&payload));
        let mut policy = RegionPolicy::new();
        let mut calls = 0u32;
        for offset in [0u64, 4096] {
            let choice = policy.select_with(offset, &payload, Profile::Balanced, |_, _| {
                calls += 1;
                payload.len()
            });
            assert_eq!(choice, Codec::Raw);
        }
        assert_eq!(calls, 2);
        assert_eq!(policy.skip_left(0), 0);
    }

    #[test]
    fn table_window_is_not_suppressed_by_an_earlier_failure() {
        let random = noise(4096);
        let table = counter(4096);
        let mut policy = RegionPolicy::new();
        assert_eq!(
            policy.select_with(0, &random, Profile::Balanced, |_, _| random.len()),
            Codec::Raw
        );
        assert_eq!(policy.skip_left(0), 1);
        let mut calls = 0u32;
        let choice = policy.select_with(4096, &table, Profile::Balanced, |_, _| {
            calls += 1;
            table.len()
        });
        assert_eq!(choice, Codec::Raw);
        assert_eq!(calls, 1);
        assert_eq!(
            policy.skip_left(0),
            1,
            "a table attempt does not consume the skip"
        );
    }

    #[test]
    fn backoff_caps_at_128() {
        let payload = noise(4096);
        let mut policy = RegionPolicy::new();
        let mut guard = 0u32;
        loop {
            while policy.skip_left(0) > 0 {
                let _ = policy.select_with(0, &payload, Profile::Balanced, |_, _| {
                    panic!("skip must not encode")
                });
                guard += 1;
            }
            let _ = policy.select_with(0, &payload, Profile::Balanced, |_, _| payload.len());
            guard += 1;
            assert!(guard < 10_000, "backoff did not reach the cap");
            if policy.skip_left(0) == BACKOFF_CAP {
                break;
            }
        }
        while policy.skip_left(0) > 0 {
            let _ = policy.select_with(0, &payload, Profile::Balanced, |_, _| {
                panic!("skip must not encode")
            });
        }
        let _ = policy.select_with(0, &payload, Profile::Cpu, |_, _| payload.len());
        assert_eq!(policy.skip_left(0), BACKOFF_CAP);
    }

    #[test]
    fn short_payload_does_not_train_the_region() {
        let payload = noise(512);
        let mut policy = RegionPolicy::new();
        let mut calls = 0u32;
        assert_eq!(
            policy.select_with(0, &payload, Profile::Balanced, |_, _| {
                calls += 1;
                1
            }),
            Codec::Raw
        );
        assert_eq!(calls, 0);
        assert_eq!(policy.skip_left(0), 0);
    }

    #[test]
    fn libzstd_compresses_a_dense_chain_and_a_false_incompressible() {
        let mut codec = CodecContext::new().expect("codec");
        let chain = counter(4096);
        assert!(looks_like_table(&chain));
        let mut policy = RegionPolicy::new();
        let chain_code = policy.select_with(0, &chain, Profile::Balanced, |codec_id, input| {
            codec
                .encode(codec_id, input)
                .expect("encode chain")
                .body
                .len()
        });
        assert_ne!(chain_code, Codec::Raw);
        assert_eq!(policy.skip_left(0), 0);

        let striped = striped(32 * 1024);
        assert!(!looks_like_table(&striped));
        let striped_code = policy.select_with(0, &striped, Profile::Balanced, |codec_id, input| {
            codec
                .encode(codec_id, input)
                .expect("encode striped")
                .body
                .len()
        });
        assert_ne!(striped_code, Codec::Raw);
        assert_eq!(policy.skip_left(0), 0);
    }

    #[test]
    fn incompressible_noise_backs_off() {
        let mut codec = CodecContext::new().expect("codec");
        let sample = noise(32 * 1024);
        assert_eq!(classify(&sample), PayloadClass::Incompressible);
        let mut policy = RegionPolicy::new();
        let code = policy.select_with(0, &sample, Profile::Balanced, |codec_id, input| {
            codec
                .encode(codec_id, input)
                .expect("encode noise")
                .body
                .len()
        });
        assert_eq!(code, Codec::Raw);
        assert_eq!(policy.skip_left(0), 1);
    }
}
