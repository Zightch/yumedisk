use crate::codec::solid::is_solid_byte;
use crate::policy::features::analyze;

/// `incompressible` 分支的特征门槛。只用于把“字节分布均匀但仍有结构”的
/// PCM、字体和机器码从 JPEG/已压缩数据里分出来。
const INCOMPRESSIBLE_DELTA_ENTROPY: f64 = 13.0;
const INCOMPRESSIBLE_BYTE_ENTROPY: f64 = 7.0;
const INCOMPRESSIBLE_REPEAT_RATE: f64 = 0.03;
const INCOMPRESSIBLE_TABLE_SCORE: f64 = 0.30;

/// 载荷的粗分类。分类只依赖最多 4096 个采样字节，成本固定。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PayloadClass {
    Empty,
    SolidByte,
    Incompressible,
    Sparse,
    Structured,
    TextLike,
}

impl PayloadClass {
    pub fn label(self) -> &'static str {
        match self {
            Self::Empty => "empty",
            Self::SolidByte => "solid-byte",
            Self::Incompressible => "incompressible",
            Self::Sparse => "sparse",
            Self::Structured => "structured",
            Self::TextLike => "text",
        }
    }
}

const SAMPLE_LIMIT: usize = 4096;

/// 从输入里等距抽取最多 4096 字节。
fn sample_bytes(input: &[u8]) -> Vec<u8> {
    if input.len() <= SAMPLE_LIMIT {
        return input.to_vec();
    }
    let step = input.len().div_ceil(SAMPLE_LIMIT);
    input.iter().step_by(step).copied().collect()
}

/// 判断载荷类别。
///
/// 规则保持简单、确定，Rust 和 Go 两侧必须给出相同结果。
pub fn classify(input: &[u8]) -> PayloadClass {
    if input.is_empty() {
        return PayloadClass::Empty;
    }
    if is_solid_byte(input) {
        return PayloadClass::SolidByte;
    }

    let sample = sample_bytes(input);
    let mut histogram = [0u32; 256];
    let mut zeros = 0u32;
    let mut printable = 0u32;
    for &byte in &sample {
        histogram[byte as usize] += 1;
        if byte == 0 {
            zeros += 1;
        }
        if byte.is_ascii_graphic() || byte == b' ' || matches!(byte, b'\r' | b'\n' | b'\t') {
            printable += 1;
        }
    }

    let total = sample.len() as u32;
    let zero_ratio = zeros as f64 / total as f64;
    let printable_ratio = printable as f64 / total as f64;
    let distinct = histogram.iter().filter(|count| **count > 0).count();

    if zero_ratio >= 0.70 {
        return PayloadClass::Sparse;
    }
    if zero_ratio >= 0.20 {
        return PayloadClass::Structured;
    }
    if distinct <= 64 && printable_ratio >= 0.80 {
        return PayloadClass::TextLike;
    }
    if distinct >= 200 && zero_ratio < 0.05 {
        // 高字节多样性不等于不可压：平滑的 PCM、字体和部分机器码也会落在
        // 这里。用 1 KiB 采样上的低阶特征把它们和 JPEG/已压缩数据分开。
        let features = analyze(input);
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
        return PayloadClass::TextLike;
    }
    PayloadClass::Structured
}
