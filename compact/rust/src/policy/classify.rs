//! Payload classification shared by the strategy and benchmark tooling.

use super::features::{
    INCOMPRESSIBLE_DELTA_ENTROPY, INCOMPRESSIBLE_REPEAT_RATE, INCOMPRESSIBLE_TABLE_SCORE,
    PayloadFeatures, analyze,
};
#[cfg(feature = "bench")]
use crate::wire::is_solid_byte;

const CLASSIFY_SAMPLE_LIMIT: usize = 4096;

const INCOMPRESSIBLE_BYTE_ENTROPY: f64 = 7.0;

/// Coarse payload category.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[cfg_attr(not(feature = "bench"), allow(dead_code))]
pub enum PayloadClass {
    Empty,
    SolidByte,
    Incompressible,
    Sparse,
    Structured,
    Text,
}

impl PayloadClass {
    #[cfg(feature = "bench")]
    pub const fn label(self) -> &'static str {
        match self {
            Self::Empty => "empty",
            Self::SolidByte => "solid-byte",
            Self::Incompressible => "incompressible",
            Self::Sparse => "sparse",
            Self::Structured => "structured",
            Self::Text => "text",
        }
    }
}

/// Classify a payload from its bytes alone.
#[cfg(feature = "bench")]
pub fn classify(input: &[u8]) -> PayloadClass {
    if input.is_empty() {
        return PayloadClass::Empty;
    }
    if is_solid_byte(input) {
        return PayloadClass::SolidByte;
    }
    classify_mixed(input, None)
}

pub(crate) fn classify_mixed(input: &[u8], features: Option<&PayloadFeatures>) -> PayloadClass {
    let step = input.len().div_ceil(CLASSIFY_SAMPLE_LIMIT);
    let mut histogram = [0usize; 256];
    let mut zeros = 0usize;
    let mut printable = 0usize;
    let mut total = 0usize;
    let mut index = 0usize;
    while index < input.len() {
        let value = input[index];
        histogram[value as usize] += 1;
        total += 1;
        if value == 0 {
            zeros += 1;
        }
        if is_printable(value) {
            printable += 1;
        }
        index += step;
    }

    let zero_ratio = zeros as f64 / total as f64;
    let printable_ratio = printable as f64 / total as f64;
    let distinct = histogram.iter().filter(|&&count| count > 0).count();

    if zero_ratio >= 0.70 {
        return PayloadClass::Sparse;
    }
    if zero_ratio >= 0.20 {
        return PayloadClass::Structured;
    }
    if distinct <= 64 && printable_ratio >= 0.80 {
        return PayloadClass::Text;
    }
    if distinct >= 200 && zero_ratio < 0.05 {
        let owned;
        let features = match features {
            Some(features) => features,
            None => {
                owned = analyze(input);
                &owned
            }
        };
        if features.delta_entropy < INCOMPRESSIBLE_DELTA_ENTROPY
            || features.byte_entropy < INCOMPRESSIBLE_BYTE_ENTROPY
            || features.repeat_rate >= INCOMPRESSIBLE_REPEAT_RATE
            || features.table_score >= INCOMPRESSIBLE_TABLE_SCORE
        {
            return PayloadClass::Structured;
        }
        return PayloadClass::Incompressible;
    }
    if printable_ratio >= 0.80 {
        return PayloadClass::Text;
    }
    PayloadClass::Structured
}

fn is_printable(value: u8) -> bool {
    (0x21..=0x7E).contains(&value) || matches!(value, b' ' | b'\r' | b'\n' | b'\t')
}
