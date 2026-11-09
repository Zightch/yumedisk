//! 压缩方式选择策略。
//!
//! [`select`] 无状态，只决定“先用哪个压缩码”。
//! [`RegionPolicy`] 是发送端的区域记忆：不可压窗口改试 zstd-1，
//! 失败后按 1 MiB 区域指数退避；像分配表的失败不进入退避。
//! [`AdaptivePolicy`] 按桶学 saving_ratio 和 cpu_per_byte，用带宽估计选码。
//! 解码不读这些状态。wire format 不变。

mod adaptive;
mod classify;
mod features;
mod region;
mod static_table;
mod static_table_lookup;

pub use adaptive::{AdaptivePolicy, BandwidthEstimator};
pub use classify::{PayloadClass, classify};
pub use features::{FeatureClass, Features, analyze, classify_feature, feature_class_of};
pub use region::{REGION_BYTES, RegionPolicy, looks_like_table};
pub use static_table::StaticTableEntry;
pub use static_table_lookup::static_code;

use crate::codec::Codec;

/// 运行档位。档位只影响选择结果，不改变 wire format。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Profile {
    /// 优先节省 CPU，适合本机或高带宽链路。
    Cpu,
    /// 默认档位，在压缩率和 CPU 之间取折中。
    Balanced,
    /// 优先节省带宽，适合高延迟或按流量计费的链路。
    Network,
}

impl Profile {
    pub const ALL: [Profile; 3] = [Profile::Cpu, Profile::Balanced, Profile::Network];

    pub fn parse(value: &str) -> Option<Self> {
        match value {
            "cpu" => Some(Self::Cpu),
            "balanced" => Some(Self::Balanced),
            "network" => Some(Self::Network),
            _ => None,
        }
    }

    pub fn label(self) -> &'static str {
        match self {
            Self::Cpu => "cpu",
            Self::Balanced => "balanced",
            Self::Network => "network",
        }
    }
}

/// 根据载荷类别、长度和档位选择一个压缩码。
pub fn select(class: PayloadClass, raw_len: usize, profile: Profile) -> Codec {
    match class {
        PayloadClass::Empty => return Codec::Raw,
        PayloadClass::SolidByte => return Codec::SolidByte,
        PayloadClass::Incompressible => return Codec::Raw,
        PayloadClass::Sparse | PayloadClass::Structured | PayloadClass::TextLike => {}
    }

    match profile {
        Profile::Cpu => {
            if raw_len < 1024 {
                Codec::Raw
            } else {
                Codec::Zstd1
            }
        }
        Profile::Balanced => match raw_len {
            0..=1023 => Codec::Raw,
            1024..=4095 => Codec::Zstd1,
            _ if class == PayloadClass::Sparse => Codec::ZstdHigh,
            _ => Codec::Zstd3,
        },
        Profile::Network => match raw_len {
            0..=1023 => Codec::Raw,
            1024..=4095 => Codec::Zstd1,
            _ if class == PayloadClass::Sparse => Codec::ZstdHigh,
            _ if class == PayloadClass::Structured && raw_len >= 32768 => Codec::ZstdHigh,
            _ => Codec::Zstd3,
        },
    }
}

/// 先分类再选择。
pub fn select_for(input: &[u8], profile: Profile) -> Codec {
    select(classify(input), input.len(), profile)
}
