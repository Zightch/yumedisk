//! Reversible byte transforms used by codecs 5 and 6.

use crate::error::{ErrorKind, Result, error};

/// First-order delta over little-endian u32 words. The first word is kept
/// verbatim and later words subtract the previous word with 32-bit wrapping.
pub fn delta_u32(input: &[u8]) -> Result<Vec<u8>> {
    if input.len() % 4 != 0 {
        return error(
            ErrorKind::InvalidTransform,
            format!("delta-u32 needs a multiple of 4 bytes, got {}", input.len()),
        );
    }
    let mut output = Vec::with_capacity(input.len());
    let mut previous = 0u32;
    for chunk in input.chunks_exact(4) {
        let word = u32::from_le_bytes([chunk[0], chunk[1], chunk[2], chunk[3]]);
        let delta = word.wrapping_sub(previous);
        output.extend_from_slice(&delta.to_le_bytes());
        previous = word;
    }
    Ok(output)
}

/// Inverse of [`delta_u32`].
pub fn undelta_u32(input: &[u8]) -> Result<Vec<u8>> {
    if input.len() % 4 != 0 {
        return error(
            ErrorKind::InvalidTransform,
            format!("delta-u32 needs a multiple of 4 bytes, got {}", input.len()),
        );
    }
    let mut output = Vec::with_capacity(input.len());
    let mut previous = 0u32;
    for chunk in input.chunks_exact(4) {
        let delta = u32::from_le_bytes([chunk[0], chunk[1], chunk[2], chunk[3]]);
        let word = delta.wrapping_add(previous);
        output.extend_from_slice(&word.to_le_bytes());
        previous = word;
    }
    Ok(output)
}

/// First-order delta over little-endian u16 words (utility used by analysis
/// tooling; not a wire codec by itself).
#[cfg(feature = "bench")]
pub fn delta_u16(input: &[u8]) -> Result<Vec<u8>> {
    if input.len() % 2 != 0 {
        return error(
            ErrorKind::InvalidTransform,
            format!("delta-u16 needs an even length, got {}", input.len()),
        );
    }
    let mut output = Vec::with_capacity(input.len());
    let mut previous = 0u16;
    for chunk in input.chunks_exact(2) {
        let word = u16::from_le_bytes([chunk[0], chunk[1]]);
        let delta = word.wrapping_sub(previous);
        output.extend_from_slice(&delta.to_le_bytes());
        previous = word;
    }
    Ok(output)
}

/// Inverse of [`delta_u16`].
#[cfg(feature = "bench")]
pub fn undelta_u16(input: &[u8]) -> Result<Vec<u8>> {
    if input.len() % 2 != 0 {
        return error(
            ErrorKind::InvalidTransform,
            format!("delta-u16 needs an even length, got {}", input.len()),
        );
    }
    let mut output = Vec::with_capacity(input.len());
    let mut previous = 0u16;
    for chunk in input.chunks_exact(2) {
        let delta = u16::from_le_bytes([chunk[0], chunk[1]]);
        let word = delta.wrapping_add(previous);
        output.extend_from_slice(&word.to_le_bytes());
        previous = word;
    }
    Ok(output)
}

/// Split 16-bit samples into a low-byte plane followed by a high-byte plane.
pub fn shuffle16(input: &[u8]) -> Result<Vec<u8>> {
    if input.len() % 2 != 0 {
        return error(
            ErrorKind::InvalidTransform,
            format!("shuffle16 needs an even length, got {}", input.len()),
        );
    }
    let half = input.len() / 2;
    let mut output = vec![0u8; input.len()];
    for (index, pair) in input.chunks_exact(2).enumerate() {
        output[index] = pair[0];
        output[half + index] = pair[1];
    }
    Ok(output)
}

/// Inverse of [`shuffle16`].
pub fn unshuffle16(input: &[u8]) -> Result<Vec<u8>> {
    if input.len() % 2 != 0 {
        return error(
            ErrorKind::InvalidTransform,
            format!("shuffle16 needs an even length, got {}", input.len()),
        );
    }
    let half = input.len() / 2;
    let mut output = vec![0u8; input.len()];
    for index in 0..half {
        output[index * 2] = input[index];
        output[index * 2 + 1] = input[half + index];
    }
    Ok(output)
}
