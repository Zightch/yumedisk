//! 变换只改变字节排列，不改压缩码和 wire format。版本 2/3 使用
//! `delta_u32`（表窗口）和 `shuffle16`（16 位样本）。

use crate::error::CompactError;

/// 对 little-endian u32 序列做一阶差分。长度必须是 4 的倍数。
pub fn delta_u32(input: &[u8]) -> Result<Vec<u8>, CompactError> {
    if input.len() % 4 != 0 {
        return Err(CompactError::InvalidTransformLength {
            len: input.len(),
            stride: 4,
        });
    }
    let mut output = Vec::with_capacity(input.len());
    let mut previous = 0u32;
    for chunk in input.chunks_exact(4) {
        let word = u32::from_le_bytes([chunk[0], chunk[1], chunk[2], chunk[3]]);
        let delta = if output.is_empty() {
            word
        } else {
            word.wrapping_sub(previous)
        };
        output.extend_from_slice(&delta.to_le_bytes());
        previous = word;
    }
    Ok(output)
}

/// 还原 [`delta_u32`]。
pub fn undelta_u32(input: &[u8]) -> Result<Vec<u8>, CompactError> {
    if input.len() % 4 != 0 {
        return Err(CompactError::InvalidTransformLength {
            len: input.len(),
            stride: 4,
        });
    }
    let mut output = Vec::with_capacity(input.len());
    let mut previous = 0u32;
    for (index, chunk) in input.chunks_exact(4).enumerate() {
        let delta = u32::from_le_bytes([chunk[0], chunk[1], chunk[2], chunk[3]]);
        let word = if index == 0 {
            delta
        } else {
            delta.wrapping_add(previous)
        };
        output.extend_from_slice(&word.to_le_bytes());
        previous = word;
    }
    Ok(output)
}

/// 把 16 位样本按字节平面拆开：所有低字节在前，所有高字节在后。
pub fn shuffle16(input: &[u8]) -> Result<Vec<u8>, CompactError> {
    if input.len() % 2 != 0 {
        return Err(CompactError::InvalidTransformLength {
            len: input.len(),
            stride: 2,
        });
    }
    let half = input.len() / 2;
    let mut output = vec![0u8; input.len()];
    for index in 0..half {
        output[index] = input[index * 2];
        output[half + index] = input[index * 2 + 1];
    }
    Ok(output)
}

/// 还原 [`shuffle16`]。
pub fn unshuffle16(input: &[u8]) -> Result<Vec<u8>, CompactError> {
    if input.len() % 2 != 0 {
        return Err(CompactError::InvalidTransformLength {
            len: input.len(),
            stride: 2,
        });
    }
    let half = input.len() / 2;
    let mut output = vec![0u8; input.len()];
    for index in 0..half {
        output[index * 2] = input[index];
        output[index * 2 + 1] = input[half + index];
    }
    Ok(output)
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
    fn delta_u32_roundtrip() {
        for input in [
            xorshift(4096, 7),
            vec![],
            (0..16384u32).flat_map(|v| v.to_le_bytes()).collect(),
        ] {
            let encoded = delta_u32(&input).expect("encode");
            let decoded = undelta_u32(&encoded).expect("decode");
            assert_eq!(decoded, input);
        }
        assert!(delta_u32(&[1, 2, 3]).is_err());
    }

    #[test]
    fn shuffle16_roundtrip() {
        for input in [xorshift(61440, 9), vec![]] {
            let encoded = shuffle16(&input).expect("encode");
            let decoded = unshuffle16(&encoded).expect("decode");
            assert_eq!(decoded, input);
        }
        assert!(shuffle16(&[1]).is_err());
    }
}
