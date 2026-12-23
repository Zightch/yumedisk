//! Benchmark-only selection profiles and experimental online policies.
//!
//! None of these types are used by the production encode/decode paths: the
//! production strategy is the frozen table in `policy`. They live under the
//! `bench` module so default host API stays focused on codec + session.

mod adaptive;
mod region;
pub use adaptive::{AdaptivePolicy, BandwidthEstimator};
pub use region::{BACKOFF_CAP, REGION_BYTES, RegionPolicy, looks_like_table};

use crate::wire::{CODEC_RAW, CODEC_SOLID_BYTE, CODEC_ZSTD_HIGH, CODEC_ZSTD1, CODEC_ZSTD3};

pub mod corpus;
pub mod measure;
pub mod replay;
pub mod report;
pub mod tools;
pub mod vectors;

pub use crate::policy::{
    FeatureClass, PayloadClass, PayloadFeatures, analyze, classify, classify_feature,
    feature_class_of, static_code,
};
pub use crate::transform::{
    delta_u16, delta_u32, shuffle16, undelta_u16, undelta_u32, unshuffle16,
};
pub use crate::wire::{
    codec_allowed, codec_label, decode_native, encode_native, highest_common, is_solid_byte,
    is_supported_version, meets_savings_floor, minimum_savings,
    validate_input as validate_native_input, validate_versions,
};

/// Selection profile used by the benchmark matrix and region policy.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Profile {
    Cpu,
    Balanced,
    Network,
}

impl Profile {
    pub const ALL: [Profile; 3] = [Profile::Cpu, Profile::Balanced, Profile::Network];

    pub const fn label(self) -> &'static str {
        match self {
            Self::Cpu => "cpu",
            Self::Balanced => "balanced",
            Self::Network => "network",
        }
    }

    pub fn parse(value: &str) -> Option<Self> {
        match value {
            "cpu" => Some(Self::Cpu),
            "balanced" => Some(Self::Balanced),
            "network" => Some(Self::Network),
            _ => None,
        }
    }
}

/// Choose a compression code from a payload class, length and profile.
pub fn select(class: PayloadClass, raw_len: usize, profile: Profile) -> u8 {
    match class {
        PayloadClass::Empty | PayloadClass::Incompressible => return CODEC_RAW,
        PayloadClass::SolidByte => return CODEC_SOLID_BYTE,
        _ => {}
    }
    match profile {
        Profile::Cpu => {
            if raw_len < 1024 {
                CODEC_RAW
            } else {
                CODEC_ZSTD1
            }
        }
        Profile::Balanced => {
            if raw_len < 1024 {
                CODEC_RAW
            } else if raw_len < 4096 {
                CODEC_ZSTD1
            } else if class == PayloadClass::Sparse {
                CODEC_ZSTD_HIGH
            } else {
                CODEC_ZSTD3
            }
        }
        Profile::Network => {
            if raw_len < 1024 {
                CODEC_RAW
            } else if raw_len < 4096 {
                CODEC_ZSTD1
            } else if class == PayloadClass::Sparse
                || (class == PayloadClass::Structured && raw_len >= 32768)
            {
                CODEC_ZSTD_HIGH
            } else {
                CODEC_ZSTD3
            }
        }
    }
}

/// Classify then select.
pub fn select_for(input: &[u8], profile: Profile) -> u8 {
    select(crate::policy::classify(input), input.len(), profile)
}
