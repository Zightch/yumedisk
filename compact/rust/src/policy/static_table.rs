//! Frozen static table for compact versions 2 and 3.
//!
//! Bucket key: payload class, feature class, and length band. Each bucket has
//! three bandwidth columns (1 Gbps, 100 Mbps, 20 Mbps) plus a minimax fallback
//! used when bandwidth is unknown. The table is frozen and must not be edited
//! in place; changes require a new vector directory.

use super::classify::PayloadClass;
use super::features::FeatureClass;
use crate::wire::{CODEC_RAW, CODEC_SOLID_BYTE, CODEC_ZSTD1, CODEC_ZSTD3};

const COLUMN_ONE_GBPS: usize = 0;
const COLUMN_HUNDRED_MBPS: usize = 1;
const COLUMN_TWENTY_MBPS: usize = 2;

/// Minimum bandwidth for the 1 Gbps column (sqrt(1 * 0.1)).
pub(crate) const STATIC_GBPS_ONE: f64 = 0.3162;
/// Minimum bandwidth for the 100 Mbps column (sqrt(0.1 * 0.02)).
pub(crate) const STATIC_GBPS_HUNDRED_MBPS: f64 = 0.0447;

#[derive(Debug, Clone, Copy)]
struct StaticTableEntry {
    payload: PayloadClass,
    feature: FeatureClass,
    size: usize,
    code: [u8; 3],
    fallback: u8,
}

const STATIC_TABLE: [StaticTableEntry; 49] = [
    StaticTableEntry { payload: PayloadClass::Incompressible, feature: FeatureClass::DenseCold, size: 32768, code: [CODEC_RAW, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_RAW },
    StaticTableEntry { payload: PayloadClass::Incompressible, feature: FeatureClass::DenseCold, size: 4096, code: [CODEC_RAW, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_RAW },
    StaticTableEntry { payload: PayloadClass::Incompressible, feature: FeatureClass::DenseCold, size: 65536, code: [CODEC_RAW, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Incompressible, feature: FeatureClass::DenseHot, size: 32768, code: [CODEC_RAW, CODEC_RAW, CODEC_ZSTD3], fallback: CODEC_RAW },
    StaticTableEntry { payload: PayloadClass::Incompressible, feature: FeatureClass::DenseHot, size: 4096, code: [CODEC_RAW, CODEC_RAW, CODEC_RAW], fallback: CODEC_RAW },
    StaticTableEntry { payload: PayloadClass::Incompressible, feature: FeatureClass::DenseHot, size: 65536, code: [CODEC_RAW, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_RAW },
    StaticTableEntry { payload: PayloadClass::Incompressible, feature: FeatureClass::DenseVHot, size: 32768, code: [CODEC_RAW, CODEC_RAW, CODEC_RAW], fallback: CODEC_RAW },
    StaticTableEntry { payload: PayloadClass::Incompressible, feature: FeatureClass::DenseVHot, size: 4096, code: [CODEC_RAW, CODEC_RAW, CODEC_RAW], fallback: CODEC_RAW },
    StaticTableEntry { payload: PayloadClass::Incompressible, feature: FeatureClass::DenseVHot, size: 65536, code: [CODEC_RAW, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_RAW },
    StaticTableEntry { payload: PayloadClass::SolidByte, feature: FeatureClass::TableCold, size: 32768, code: [CODEC_SOLID_BYTE, CODEC_SOLID_BYTE, CODEC_SOLID_BYTE], fallback: CODEC_SOLID_BYTE },
    StaticTableEntry { payload: PayloadClass::SolidByte, feature: FeatureClass::TableCold, size: 4096, code: [CODEC_SOLID_BYTE, CODEC_SOLID_BYTE, CODEC_SOLID_BYTE], fallback: CODEC_SOLID_BYTE },
    StaticTableEntry { payload: PayloadClass::SolidByte, feature: FeatureClass::TableCold, size: 65536, code: [CODEC_SOLID_BYTE, CODEC_SOLID_BYTE, CODEC_SOLID_BYTE], fallback: CODEC_SOLID_BYTE },
    StaticTableEntry { payload: PayloadClass::Sparse, feature: FeatureClass::AudioHigh, size: 4096, code: [CODEC_ZSTD3, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD3 },
    StaticTableEntry { payload: PayloadClass::Sparse, feature: FeatureClass::AudioLow, size: 32768, code: [CODEC_ZSTD1, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Sparse, feature: FeatureClass::TableCold, size: 32768, code: [CODEC_ZSTD1, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Sparse, feature: FeatureClass::TableCold, size: 4096, code: [CODEC_ZSTD1, CODEC_ZSTD1, CODEC_ZSTD1], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Sparse, feature: FeatureClass::TableCold, size: 65536, code: [CODEC_ZSTD1, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::AudioHigh, size: 32768, code: [CODEC_ZSTD1, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::AudioHigh, size: 4096, code: [CODEC_RAW, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::AudioHigh, size: 65536, code: [CODEC_ZSTD1, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::AudioLow, size: 32768, code: [CODEC_ZSTD1, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::AudioLow, size: 4096, code: [CODEC_RAW, CODEC_ZSTD1, CODEC_ZSTD1], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::AudioLow, size: 65536, code: [CODEC_ZSTD1, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::DenseCold, size: 32768, code: [CODEC_RAW, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::DenseCold, size: 4096, code: [CODEC_RAW, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_RAW },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::DenseCold, size: 65536, code: [CODEC_RAW, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::DenseHot, size: 32768, code: [CODEC_RAW, CODEC_ZSTD1, CODEC_ZSTD1], fallback: CODEC_RAW },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::DenseHot, size: 65536, code: [CODEC_ZSTD1, CODEC_ZSTD1, CODEC_ZSTD1], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::DenseVHot, size: 65536, code: [CODEC_RAW, CODEC_ZSTD1, CODEC_ZSTD1], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::RepeatHigh, size: 32768, code: [CODEC_ZSTD1, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::RepeatHigh, size: 4096, code: [CODEC_RAW, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::RepeatHigh, size: 65536, code: [CODEC_ZSTD1, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::RepeatLow, size: 32768, code: [CODEC_RAW, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::RepeatLow, size: 4096, code: [CODEC_RAW, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_RAW },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::RepeatLow, size: 65536, code: [CODEC_RAW, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::TableCold, size: 32768, code: [CODEC_ZSTD1, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::TableCold, size: 4096, code: [CODEC_ZSTD1, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::TableCold, size: 65536, code: [CODEC_ZSTD1, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::TableHot, size: 32768, code: [CODEC_ZSTD1, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::TableHot, size: 4096, code: [CODEC_RAW, CODEC_ZSTD1, CODEC_ZSTD1], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Structured, feature: FeatureClass::TableHot, size: 65536, code: [CODEC_ZSTD1, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Text, feature: FeatureClass::AudioHigh, size: 32768, code: [CODEC_ZSTD1, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Text, feature: FeatureClass::AudioHigh, size: 4096, code: [CODEC_ZSTD1, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Text, feature: FeatureClass::AudioHigh, size: 65536, code: [CODEC_ZSTD3, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD3 },
    StaticTableEntry { payload: PayloadClass::Text, feature: FeatureClass::AudioLow, size: 32768, code: [CODEC_ZSTD1, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Text, feature: FeatureClass::RepeatHigh, size: 32768, code: [CODEC_ZSTD1, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Text, feature: FeatureClass::RepeatHigh, size: 4096, code: [CODEC_ZSTD1, CODEC_ZSTD1, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Text, feature: FeatureClass::RepeatHigh, size: 65536, code: [CODEC_ZSTD1, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
    StaticTableEntry { payload: PayloadClass::Text, feature: FeatureClass::RepeatLow, size: 32768, code: [CODEC_ZSTD1, CODEC_ZSTD3, CODEC_ZSTD3], fallback: CODEC_ZSTD1 },
];

fn static_size_band(raw_len: usize) -> usize {
    if raw_len <= 8192 {
        4096
    } else if raw_len <= 32768 {
        32768
    } else {
        65536
    }
}

fn static_column(gbps: f64) -> Option<usize> {
    if !gbps.is_finite() || gbps <= 0.0 {
        None
    } else if gbps >= STATIC_GBPS_ONE {
        Some(COLUMN_ONE_GBPS)
    } else if gbps >= STATIC_GBPS_HUNDRED_MBPS {
        Some(COLUMN_HUNDRED_MBPS)
    } else {
        Some(COLUMN_TWENTY_MBPS)
    }
}

/// Look up the frozen table. Unknown buckets use raw.
pub fn static_code(
    payload: PayloadClass,
    feature: FeatureClass,
    raw_len: usize,
    gbps: f64,
) -> u8 {
    let size = static_size_band(raw_len);
    let column = static_column(gbps);
    for entry in &STATIC_TABLE {
        if entry.payload != payload || entry.feature != feature || entry.size != size {
            continue;
        }
        return match column {
            Some(column) => entry.code[column],
            None => entry.fallback,
        };
    }
    CODEC_RAW
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn table_is_frozen_and_bounded() {
        assert_eq!(STATIC_TABLE.len(), 49);
        for entry in &STATIC_TABLE {
            assert!(matches!(
                entry.fallback,
                CODEC_RAW | CODEC_ZSTD1 | CODEC_ZSTD3 | CODEC_SOLID_BYTE
            ));
        }
    }

    #[test]
    fn column_thresholds_and_size_bands() {
        assert_eq!(static_column(1.0), Some(COLUMN_ONE_GBPS));
        assert_eq!(static_column(0.3162), Some(COLUMN_ONE_GBPS));
        assert_eq!(static_column(0.3161), Some(COLUMN_HUNDRED_MBPS));
        assert_eq!(static_column(0.0447), Some(COLUMN_HUNDRED_MBPS));
        assert_eq!(static_column(0.0446), Some(COLUMN_TWENTY_MBPS));
        assert_eq!(static_column(0.0), None);
        assert_eq!(static_column(-1.0), None);
        assert_eq!(static_column(f64::NAN), None);
        assert_eq!(static_column(f64::INFINITY), None);
        assert_eq!(static_column(f64::NEG_INFINITY), None);
        assert_eq!(
            static_code(
                PayloadClass::Structured,
                FeatureClass::AudioHigh,
                4096,
                f64::NAN
            ),
            static_code(
                PayloadClass::Structured,
                FeatureClass::AudioHigh,
                4096,
                0.0
            )
        );
        assert_eq!(static_size_band(4096), 4096);
        assert_eq!(static_size_band(8192), 4096);
        assert_eq!(static_size_band(8193), 32768);
        assert_eq!(static_size_band(32768), 32768);
        assert_eq!(static_size_band(32769), 65536);
        assert_eq!(
            static_code(
                PayloadClass::Structured,
                FeatureClass::AudioHigh,
                4096,
                1.0
            ),
            CODEC_RAW
        );
        assert_eq!(
            static_code(
                PayloadClass::Structured,
                FeatureClass::AudioHigh,
                4096,
                0.0
            ),
            CODEC_ZSTD1
        );
        assert_eq!(
            static_code(
                PayloadClass::Empty,
                FeatureClass::DenseCold,
                65536,
                1.0
            ),
            CODEC_RAW
        );
    }
}
