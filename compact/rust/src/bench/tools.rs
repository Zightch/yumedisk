//! Benchmark-only helpers.
//!
//! These entry points wrap the pooled codec contexts for candidate tooling and
//! vectors; they are unavailable without the `bench` feature.

use crate::error::error;
use crate::wire::{is_solid_byte, meets_savings_floor, validate_body_size, validate_input};
use crate::{CODEC_RAW, CODEC_SOLID_BYTE, CompactSession, ErrorKind, Result, VERSION_V3};

/// Measure a compressed candidate even if it expands past the wire limit.
/// Only the size is exposed; the oversized body cannot be sent by mistake.
pub fn compressed_len(session: &CompactSession, code: u8, input: &[u8]) -> Result<usize> {
    validate_input(input)?;
    session.compress(code, input).map(|body| body.len())
}

/// Encode with a specific code without applying the savings floor.
pub fn encode_code(session: &CompactSession, code: u8, input: &[u8]) -> Result<Vec<u8>> {
    validate_input(input)?;
    match code {
        CODEC_RAW => Ok(input.to_vec()),
        CODEC_SOLID_BYTE if input.is_empty() => error(
            ErrorKind::EmptyInput,
            "empty input cannot be encoded as solid-byte",
        ),
        CODEC_SOLID_BYTE if !is_solid_byte(input) => error(
            ErrorKind::NotSolidByte,
            "input is not a single repeated byte",
        ),
        CODEC_SOLID_BYTE => Ok(vec![input[0]]),
        _ => {
            let body = session.compress(code, input)?;
            validate_body_size(&body)?;
            Ok(body)
        }
    }
}

/// Encode with a specific code and fall back to raw below the savings floor.
pub fn encode_code_with_fallback(
    session: &CompactSession,
    code: u8,
    input: &[u8],
) -> Result<Vec<u8>> {
    match encode_code(session, code, input) {
        Ok(body)
            if matches!(code, CODEC_RAW | CODEC_SOLID_BYTE)
                || meets_savings_floor(input.len(), body.len()) =>
        {
            Ok(body)
        }
        Err(err) if err.kind() != ErrorKind::BodyTooLarge => Err(err),
        _ => Ok(input.to_vec()),
    }
}

/// Decode a body using any implemented code; code 4 and unknown codes fail.
pub fn decode_code(
    session: &CompactSession,
    code: u8,
    body: &[u8],
    expected_len: usize,
) -> Result<Vec<u8>> {
    session.decode(VERSION_V3, code, body, expected_len)
}
