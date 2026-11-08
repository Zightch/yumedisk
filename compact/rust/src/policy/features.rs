//! 分类用的低成本特征。
//!
//! 只从最多 1 KiB 的对齐采样上算，成本固定。采样规则、公式和门槛与
//! Go 侧 `features.go` 一致。

/// 16 位采样上限，正好 1 KiB。
const WORD_LIMIT: usize = 512;
/// 32 位采样上限。
const DWORD_LIMIT: usize = 256;
/// `repeat_rate` 的直接映射表槽数。
const SLOT_COUNT: usize = 128;

/// 分类用的低成本特征。
#[derive(Debug, Clone, Copy, Default, PartialEq)]
pub struct Features {
    /// 采样字节的一阶熵，单位 bit/byte，范围 0..8。
    pub byte_entropy: f64,
    /// 相邻 16 位字差值的熵，单位 bit，范围 0..16。
    /// 平滑的 PCM 和递增表项低，JPEG/PNG/已压缩数据接近 16。
    pub delta_entropy: f64,
    /// 32 位字在采样里重复出现的比例，范围 0..1。
    pub repeat_rate: f64,
    /// 相邻 32 位字差值落在 ±4096 内的比例，范围 0..1。
    pub table_score: f64,
}

/// 计算载荷特征。16 位和 32 位各自按对齐步长采样，最多读 1 KiB / 1 KiB，
/// 保证不会因为跨度采样把字拆开。
pub fn analyze(input: &[u8]) -> Features {
    let mut byte_histogram = [0usize; 256];
    let mut delta_high = [0usize; 256];
    let mut delta_low = [0usize; 256];

    let words = input.len() / 2;
    if words == 0 {
        return Features::default();
    }
    let step = words.div_ceil(WORD_LIMIT).max(1);
    let count = words.div_ceil(step).min(WORD_LIMIT);

    let mut previous = 0u16;
    let mut sampled_bytes = 0usize;
    for index in 0..count {
        let position = index * step * 2;
        if position + 1 >= input.len() {
            break;
        }
        let value = u16::from_le_bytes([input[position], input[position + 1]]);
        byte_histogram[input[position] as usize] += 1;
        byte_histogram[input[position + 1] as usize] += 1;
        sampled_bytes += 2;
        let delta = value.wrapping_sub(previous);
        delta_high[(delta >> 8) as usize] += 1;
        delta_low[(delta & 0xff) as usize] += 1;
        previous = value;
    }

    let dwords = input.len() / 4;
    let step4 = dwords.div_ceil(DWORD_LIMIT).max(1);
    let count4 = dwords.div_ceil(step4).min(DWORD_LIMIT);

    let mut tags = [0u32; SLOT_COUNT];
    let mut used = [false; SLOT_COUNT];
    let mut previous_word = 0u32;
    let mut repeats = 0usize;
    let mut table_hits = 0usize;
    let mut seen = 0usize;
    for index in 0..count4 {
        let position = index * step4 * 4;
        if position + 3 >= input.len() {
            break;
        }
        let word = u32::from_le_bytes([
            input[position],
            input[position + 1],
            input[position + 2],
            input[position + 3],
        ]);
        if seen > 0 {
            let delta = word.wrapping_sub(previous_word) as i32;
            if (-4096..=4096).contains(&delta) {
                table_hits += 1;
            }
        }
        let slot = (word.wrapping_mul(2_654_435_761) >> 24) as usize & (SLOT_COUNT - 1);
        if used[slot] && tags[slot] == word {
            repeats += 1;
        } else {
            used[slot] = true;
            tags[slot] = word;
        }
        previous_word = word;
        seen += 1;
    }

    Features {
        byte_entropy: entropy(&byte_histogram, sampled_bytes),
        delta_entropy: entropy(&delta_high, count) + entropy(&delta_low, count),
        repeat_rate: ratio(repeats, seen),
        table_score: ratio(table_hits, seen),
    }
}

fn entropy(histogram: &[usize], total: usize) -> f64 {
    if total == 0 {
        return 0.0;
    }
    let total = total as f64;
    let mut sum = 0.0;
    for &count in histogram {
        if count == 0 {
            continue;
        }
        let p = count as f64 / total;
        sum -= p * p.log2();
    }
    sum
}

fn ratio(part: usize, total: usize) -> f64 {
    if total == 0 {
        0.0
    } else {
        part as f64 / total as f64
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn xorshift(len: usize, mut state: u64) -> Vec<u8> {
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
    fn separates_noise_from_counters() {
        let noise = analyze(&xorshift(32 * 1024, 0x5eed5eed));
        assert!(noise.byte_entropy > 7.5, "{noise:?}");
        assert!(noise.delta_entropy > 14.5, "{noise:?}");
        assert!(noise.repeat_rate < 0.02, "{noise:?}");
        assert!(noise.table_score < 0.02, "{noise:?}");

        let mut counters = Vec::with_capacity(32 * 1024);
        for index in 0..(32 * 1024 / 4) {
            counters.extend_from_slice(&(index as u32).to_le_bytes());
        }
        let table = analyze(&counters);
        assert!(table.delta_entropy < 6.0, "{table:?}");
        assert!(table.table_score > 0.95, "{table:?}");
    }

    #[test]
    fn repeated_words_have_high_repeat_rate() {
        let mut repeated = Vec::with_capacity(32 * 1024);
        for index in 0..(32 * 1024 / 4) {
            let value = if index % 3 == 0 {
                0x1234_5678u32
            } else {
                0xdead_beef
            };
            repeated.extend_from_slice(&value.to_le_bytes());
        }
        let features = analyze(&repeated);
        assert!(features.repeat_rate > 0.5, "{features:?}");
    }

    #[test]
    fn empty_input_is_zero() {
        assert_eq!(analyze(&[]), Features::default());
        assert_eq!(analyze(&[1]), Features::default());
    }
}
