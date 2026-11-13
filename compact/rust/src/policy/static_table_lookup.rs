//! 冻结静态表的运行时入口。表本身由 `cmd/table-freeze` 生成，
//! 桶键只用发送端算得出来的字段：payload 类别、特征档和长度档。

use super::classify::PayloadClass;
use super::features::FeatureClass;
use super::static_table::STATIC_TABLE_RUST;
use crate::codec::Codec;

const GBPS_ONE: f64 = 0.3162; // sqrt(1 * 0.1)
const GBPS_HUNDRED_MBPS: f64 = 0.0447; // sqrt(0.1 * 0.02)

/// 把任意窗口长度映射到三个测过的长度之一。
fn size_band(raw_len: usize) -> usize {
    if raw_len <= 8192 {
        4096
    } else if raw_len <= 32768 {
        32768
    } else {
        61440
    }
}

/// 用 `B_hat`（Gbps）选三列之一；未知链路返回 `None`，用兜底码。
fn column(gbps: Option<f64>) -> Option<usize> {
    let gbps = gbps?;
    if gbps <= 0.0 {
        return None;
    }
    if gbps >= GBPS_ONE {
        Some(0)
    } else if gbps >= GBPS_HUNDRED_MBPS {
        Some(1)
    } else {
        Some(2)
    }
}

/// 查 Rust 侧的冻结表。未知桶返回 `Codec::Raw`。
pub fn static_code(
    payload: PayloadClass,
    feature: FeatureClass,
    raw_len: usize,
    gbps: Option<f64>,
) -> Codec {
    let size = size_band(raw_len);
    let col = column(gbps);
    for entry in STATIC_TABLE_RUST {
        if entry.payload == payload.label()
            && entry.feature == feature.label()
            && entry.size == size
        {
            return match col {
                Some(index) => entry.code[index],
                None => entry.fallback,
            };
        }
    }
    Codec::Raw
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn selects_column_by_bandwidth() {
        let entry = &STATIC_TABLE_RUST[0];
        let payload = match entry.payload {
            "solid-byte" => PayloadClass::SolidByte,
            "incompressible" => PayloadClass::Incompressible,
            "sparse" => PayloadClass::Sparse,
            "structured" => PayloadClass::Structured,
            "text" => PayloadClass::TextLike,
            _ => PayloadClass::Empty,
        };
        assert_eq!(entry.size, 32768);
        assert_eq!(
            static_code(payload, feature_for(entry.feature), entry.size, Some(1.0)),
            entry.code[0]
        );
        assert_eq!(
            static_code(payload, feature_for(entry.feature), entry.size, Some(0.1)),
            entry.code[1]
        );
        assert_eq!(
            static_code(payload, feature_for(entry.feature), entry.size, Some(0.02)),
            entry.code[2]
        );
        assert_eq!(
            static_code(payload, feature_for(entry.feature), entry.size, None),
            entry.fallback
        );
    }

    #[test]
    fn bandwidth_column_changes_code() {
        // 冻结表里 structured|audio-high|4096：1 Gbps 列是 raw，兜底列是 zstd-1。
        assert_eq!(
            static_code(
                PayloadClass::Structured,
                FeatureClass::AudioHigh,
                4096,
                Some(1.0)
            ),
            Codec::Raw
        );
        assert_eq!(
            static_code(
                PayloadClass::Structured,
                FeatureClass::AudioHigh,
                4096,
                None
            ),
            Codec::Zstd1
        );
    }

    #[test]
    fn unknown_bucket_is_raw() {
        assert_eq!(
            static_code(
                PayloadClass::Empty,
                FeatureClass::DenseCold,
                61440,
                Some(1.0)
            ),
            Codec::Raw
        );
    }

    #[test]
    fn column_thresholds() {
        assert_eq!(column(None), None);
        assert_eq!(column(Some(0.0)), None);
        assert_eq!(column(Some(1.0)), Some(0));
        assert_eq!(column(Some(0.3162)), Some(0));
        assert_eq!(column(Some(0.3161)), Some(1));
        assert_eq!(column(Some(0.0447)), Some(1));
        assert_eq!(column(Some(0.0446)), Some(2));
    }

    fn feature_for(label: &str) -> FeatureClass {
        match label {
            "table-hot" => FeatureClass::TableHot,
            "table-cold" => FeatureClass::TableCold,
            "audio-low" => FeatureClass::AudioLow,
            "audio-high" => FeatureClass::AudioHigh,
            "repeat-high" => FeatureClass::RepeatHigh,
            "repeat-low" => FeatureClass::RepeatLow,
            "dense-vhot" => FeatureClass::DenseVeryHot,
            "dense-hot" => FeatureClass::DenseHot,
            _ => FeatureClass::DenseCold,
        }
    }
}
