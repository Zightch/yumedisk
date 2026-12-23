//! Low-cost payload feature extraction used by classification and frozen
//! static-table bucketing.

const FEATURE_WORD_LIMIT: usize = 512;
const FEATURE_DWORD_LIMIT: usize = 256;
const FEATURE_SLOT_COUNT: usize = 128;

/// Features sampled from at most 1 KiB of aligned 16/32-bit words.
#[derive(Debug, Clone, Copy, PartialEq, Default)]
pub struct PayloadFeatures {
    /// First-order byte entropy in bits per byte, range 0..8, over the sampled
    /// bytes.
    pub byte_entropy: f64,
    /// Sum of high- and low-byte entropy of sampled 16-bit word deltas. The
    /// first sampled word is differenced against `previous = 0`, so its
    /// synthetic delta is included in the entropy denominator.
    pub delta_entropy: f64,
    /// Fraction of sampled 32-bit words hitting a previously seen word in a
    /// 128-slot direct-mapped table.
    pub repeat_rate: f64,
    /// Fraction of adjacent 32-bit word deltas within +/-4096. The denominator
    /// includes the first sampled word, which has no predecessor and is never
    /// counted as a hit.
    pub table_score: f64,
}

/// Coarse feature bucket used by the frozen static table.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum FeatureClass {
    TableHot,
    TableCold,
    AudioLow,
    AudioHigh,
    RepeatHigh,
    RepeatLow,
    DenseVHot,
    DenseHot,
    DenseCold,
}

impl FeatureClass {
    #[cfg(feature = "bench")]
    pub const fn label(self) -> &'static str {
        match self {
            Self::TableHot => "table-hot",
            Self::TableCold => "table-cold",
            Self::AudioLow => "audio-low",
            Self::AudioHigh => "audio-high",
            Self::RepeatHigh => "repeat-high",
            Self::RepeatLow => "repeat-low",
            Self::DenseVHot => "dense-vhot",
            Self::DenseHot => "dense-hot",
            Self::DenseCold => "dense-cold",
        }
    }

    pub(crate) const fn is_table(self) -> bool {
        matches!(self, Self::TableHot | Self::TableCold)
    }

    pub(crate) const fn is_audio(self) -> bool {
        matches!(self, Self::AudioLow | Self::AudioHigh)
    }
}

pub(super) const INCOMPRESSIBLE_DELTA_ENTROPY: f64 = 13.0;
pub(super) const INCOMPRESSIBLE_REPEAT_RATE: f64 = 0.03;
pub(super) const INCOMPRESSIBLE_TABLE_SCORE: f64 = 0.30;

/// Classify feature bucket by fixed priority.
pub fn classify_feature(features: PayloadFeatures) -> FeatureClass {
    if features.table_score >= INCOMPRESSIBLE_TABLE_SCORE {
        if features.byte_entropy >= 6.0 {
            FeatureClass::TableHot
        } else {
            FeatureClass::TableCold
        }
    } else if features.delta_entropy < 9.0 {
        FeatureClass::AudioLow
    } else if features.delta_entropy < INCOMPRESSIBLE_DELTA_ENTROPY {
        FeatureClass::AudioHigh
    } else if features.repeat_rate >= 0.10 {
        FeatureClass::RepeatHigh
    } else if features.repeat_rate >= INCOMPRESSIBLE_REPEAT_RATE {
        FeatureClass::RepeatLow
    } else if features.byte_entropy >= 7.7 {
        FeatureClass::DenseVHot
    } else if features.byte_entropy >= 7.4 {
        FeatureClass::DenseHot
    } else {
        FeatureClass::DenseCold
    }
}

/// Convenience wrapper combining sampling and feature bucketing.
#[cfg(feature = "bench")]
pub fn feature_class_of(input: &[u8]) -> FeatureClass {
    classify_feature(analyze(input))
}

/// Compute the four sampled features.
pub fn analyze(input: &[u8]) -> PayloadFeatures {
    let mut byte_histogram = [0usize; 256];
    let mut delta_high = [0usize; 256];
    let mut delta_low = [0usize; 256];

    let words = input.len() / 2;
    let step = words.div_ceil(FEATURE_WORD_LIMIT).max(1);
    let count = words.div_ceil(step).min(FEATURE_WORD_LIMIT);

    // The first sampled word is differenced against previous = 0 and therefore
    // contributes a synthetic first delta to both histograms.
    let mut previous = 0u16;
    for index in 0..count {
        let position = index * step * 2;
        if position + 1 >= input.len() {
            break;
        }
        let value = u16::from_le_bytes([input[position], input[position + 1]]);
        byte_histogram[input[position] as usize] += 1;
        byte_histogram[input[position + 1] as usize] += 1;
        let delta = value.wrapping_sub(previous);
        delta_high[(delta >> 8) as usize] += 1;
        delta_low[(delta & 0xFF) as usize] += 1;
        previous = value;
    }

    let dwords = input.len() / 4;
    let step4 = dwords.div_ceil(FEATURE_DWORD_LIMIT).max(1);
    let count4 = dwords.div_ceil(step4).min(FEATURE_DWORD_LIMIT);

    let mut tags = [0u32; FEATURE_SLOT_COUNT];
    let mut used = [false; FEATURE_SLOT_COUNT];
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
            // `seen` still includes the first sampled word, which has no
            // predecessor and can never count as a table hit.
            let delta = word.wrapping_sub(previous_word) as i32;
            if (-4096..=4096).contains(&delta) {
                table_hits += 1;
            }
        }
        let slot = ((word.wrapping_mul(2_654_435_761) >> 24) as usize) & (FEATURE_SLOT_COUNT - 1);
        if used[slot] && tags[slot] == word {
            repeats += 1;
        } else {
            used[slot] = true;
            tags[slot] = word;
        }
        previous_word = word;
        seen += 1;
    }

    PayloadFeatures {
        byte_entropy: entropy(&byte_histogram, count * 2),
        delta_entropy: entropy(&delta_high, count) + entropy(&delta_low, count),
        repeat_rate: ratio(repeats, seen),
        table_score: ratio(table_hits, seen),
    }
}

fn entropy(histogram: &[usize], total: usize) -> f64 {
    if total == 0 {
        return 0.0;
    }
    let mut sum = 0.0f64;
    for &count in histogram {
        if count == 0 {
            continue;
        }
        let probability = count as f64 / total as f64;
        sum -= probability * probability.log2();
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
