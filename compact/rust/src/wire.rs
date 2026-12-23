use crate::error::{CompactError, ErrorKind, Result, error};

/// Raw payload, stored verbatim.
pub const CODEC_RAW: u8 = 0;
/// A single zstd frame at level 1.
pub const CODEC_ZSTD1: u8 = 1;
/// A single zstd frame at level 3.
pub const CODEC_ZSTD3: u8 = 2;
/// A single zstd frame at level 10 (versions 2 and 3 only).
pub const CODEC_ZSTD_HIGH: u8 = 3;
// Code 4 was the removed chunked-flate implementation. It stays reserved and
// every version rejects it.
/// Little-endian u32 first-order delta followed by zstd-1 (versions 2 and 3 only).
pub const CODEC_DELTA_U32_ZSTD1: u8 = 5;
/// 16-bit byte-plane shuffle followed by zstd-1 (versions 2 and 3 only).
pub const CODEC_SHUFFLE16_ZSTD1: u8 = 6;
/// One repeated byte for the whole payload.
pub const CODEC_SOLID_BYTE: u8 = 255;

/// Largest accepted raw and decoded payload, and largest encoded body.
pub const MAX_RAW_BYTES: usize = 64 * 1024;
pub const MIN_SAVINGS_BYTES: usize = 64;
pub const MIN_SAVINGS_PERCENT: usize = 5;
pub const ZSTD_HIGH_LEVEL: i32 = 10;

/// Version 0 is handled natively by the endpoint as raw/solid.
pub const VERSION_RAW: u16 = 0;
/// Baseline length-based zstd version.
pub const VERSION_V1: u16 = 1;
/// Frozen static-table policy for cache-off sending units.
pub const VERSION_V2: u16 = 2;
/// Static-table policy without the 4 KiB raw escape for cache-on sending units.
pub const VERSION_V3: u16 = 3;

/// Maximum number of entries in a negotiated version set.
pub const MAX_VERSION_COUNT: usize = 64;

/// Compact implementation versions. Version 0 stays outside this set.
pub const SUPPORTED_VERSIONS: [u16; 3] = [VERSION_V1, VERSION_V2, VERSION_V3];

/// Names used by reports, vectors and diagnostics.
pub const fn codec_label(code: u8) -> &'static str {
    match code {
        CODEC_RAW => "raw",
        CODEC_ZSTD1 => "zstd-1",
        CODEC_ZSTD3 => "zstd-3",
        CODEC_ZSTD_HIGH => "zstd-high",
        CODEC_DELTA_U32_ZSTD1 => "delta-u32+zstd-1",
        CODEC_SHUFFLE16_ZSTD1 => "shuffle16+zstd-1",
        CODEC_SOLID_BYTE => "solid-byte",
        _ => "",
    }
}

/// Required saving for a compressed body: `max(64 B, ceil(raw_len * 5%))`.
pub fn minimum_savings(raw_len: usize) -> usize {
    let percent = (raw_len / 100) * MIN_SAVINGS_PERCENT
        + ((raw_len % 100) * MIN_SAVINGS_PERCENT).div_ceil(100);
    percent.max(MIN_SAVINGS_BYTES)
}

/// Whether a compressed body meets the minimum savings floor.
pub fn meets_savings_floor(raw_len: usize, encoded_len: usize) -> bool {
    raw_len.saturating_sub(encoded_len) >= minimum_savings(raw_len)
}

/// Whether every byte of a non-empty input is identical.
pub fn is_solid_byte(input: &[u8]) -> bool {
    match input.split_first() {
        None => false,
        Some((&first, rest)) => rest.iter().all(|&value| value == first),
    }
}

/// Validate a negotiated version set: non-empty, at most 64 entries, sorted,
/// unique, and containing version 0.
#[cfg(feature = "bench")]
pub fn validate_versions(versions: &[u16]) -> bool {
    let Some(&first) = versions.first() else {
        return false;
    };
    if first != VERSION_RAW || versions.len() > MAX_VERSION_COUNT {
        return false;
    }
    versions.windows(2).all(|pair| pair[0] < pair[1])
}

/// Highest common version greater than 0, or `None` when there is no overlap.
#[cfg(feature = "bench")]
pub fn highest_common(client: &[u16], server: &[u16]) -> Option<u16> {
    let mut best = None;
    for &client_version in client {
        if client_version == VERSION_RAW || !server.contains(&client_version) {
            continue;
        }
        if best.is_none_or(|current| client_version > current) {
            best = Some(client_version);
        }
    }
    best
}

/// Whether the codec implementation supports `version` for encoding/decoding.
pub fn is_supported_version(version: u16) -> bool {
    SUPPORTED_VERSIONS.contains(&version)
}

pub(crate) fn validate_supported_version(version: u16) -> Result<()> {
    if is_supported_version(version) {
        Ok(())
    } else {
        error(
            ErrorKind::UnsupportedVersion,
            format!("unsupported compact version {version}"),
        )
    }
}

/// Whether `code` is accepted by a decoder of `version`.
///
/// This is the single version-to-code table shared by decode, version 0 native
/// helpers and bench tooling: version 0 allows only raw/solid, version 1
/// allows `0/1/2/255`, versions 2 and 3 allow `0/1/2/3/5/6/255`, and every
/// unsupported version accepts nothing.
pub fn codec_allowed(version: u16, code: u8) -> bool {
    match version {
        VERSION_RAW => matches!(code, CODEC_RAW | CODEC_SOLID_BYTE),
        VERSION_V1 => matches!(
            code,
            CODEC_RAW | CODEC_ZSTD1 | CODEC_ZSTD3 | CODEC_SOLID_BYTE
        ),
        VERSION_V2 | VERSION_V3 => matches!(
            code,
            CODEC_RAW
                | CODEC_ZSTD1
                | CODEC_ZSTD3
                | CODEC_ZSTD_HIGH
                | CODEC_DELTA_U32_ZSTD1
                | CODEC_SHUFFLE16_ZSTD1
                | CODEC_SOLID_BYTE
        ),
        _ => false,
    }
}

/// Version 0 native raw/solid codec helpers. Version 0 never enters the
/// compressed codec contexts; endpoints handle it directly.
#[cfg(feature = "bench")]
pub fn encode_native(input: &[u8]) -> Result<(u8, Vec<u8>)> {
    validate_input(input)?;
    if is_solid_byte(input) {
        return Ok((CODEC_SOLID_BYTE, vec![input[0]]));
    }
    Ok((CODEC_RAW, input.to_vec()))
}

/// Decode a version 0 raw/solid body while enforcing protocol bounds.
#[cfg(any(test, feature = "bench"))]
pub fn decode_native(code: u8, body: &[u8], expected_len: usize) -> Result<Vec<u8>> {
    if !codec_allowed(VERSION_RAW, code) {
        return error(
            ErrorKind::UnknownCodec,
            format!("version 0 does not allow code {code}"),
        );
    }
    validate_decode_shape(body, expected_len)?;
    decode_uncompressed(code, body, expected_len)
}

/// Check the raw length before either native or compressed encoding.
pub fn validate_input(input: &[u8]) -> Result<()> {
    if input.len() > MAX_RAW_BYTES {
        return error(
            ErrorKind::RawTooLarge,
            format!(
                "raw payload is {} bytes, limit is {}",
                input.len(),
                MAX_RAW_BYTES
            ),
        );
    }
    Ok(())
}

pub(crate) fn validate_decode_shape(body: &[u8], expected_len: usize) -> Result<()> {
    if expected_len == 0 || expected_len > MAX_RAW_BYTES {
        return error(
            ErrorKind::InvalidExpectedLength,
            format!("invalid expected length {expected_len}"),
        );
    }
    validate_body_size(body)
}

pub(crate) fn validate_body_size(body: &[u8]) -> Result<()> {
    if body.len() > MAX_RAW_BYTES {
        return error(
            ErrorKind::BodyTooLarge,
            format!(
                "encoded body is {} bytes, limit is {}",
                body.len(),
                MAX_RAW_BYTES
            ),
        );
    }
    Ok(())
}

pub(crate) fn decode_uncompressed(code: u8, body: &[u8], expected_len: usize) -> Result<Vec<u8>> {
    match code {
        CODEC_RAW => {
            if body.len() != expected_len {
                return error(
                    ErrorKind::LengthMismatch,
                    format!(
                        "decoded length is {}, expected {}",
                        body.len(),
                        expected_len
                    ),
                );
            }
            Ok(body.to_vec())
        }
        CODEC_SOLID_BYTE => {
            if body.len() != 1 {
                return error(
                    ErrorKind::TruncatedBody,
                    format!("body needs 1 byte, got {}", body.len()),
                );
            }
            Ok(vec![body[0]; expected_len])
        }
        _ => error(
            ErrorKind::UnknownCodec,
            format!("unknown compression code {code}"),
        ),
    }
}

impl From<CompactError> for std::io::Error {
    fn from(error: CompactError) -> Self {
        std::io::Error::other(error)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn savings_floor_rounds_up_without_overflow() {
        assert_eq!(minimum_savings(1280), 64);
        assert_eq!(minimum_savings(1281), 65);
        assert_eq!(minimum_savings(usize::MAX), usize::MAX.div_ceil(20));
    }

    fn expected_allowed(version: u16, code: u8) -> bool {
        match version {
            VERSION_RAW => matches!(code, CODEC_RAW | CODEC_SOLID_BYTE),
            VERSION_V1 => matches!(
                code,
                CODEC_RAW | CODEC_ZSTD1 | CODEC_ZSTD3 | CODEC_SOLID_BYTE
            ),
            VERSION_V2 | VERSION_V3 => matches!(
                code,
                CODEC_RAW
                    | CODEC_ZSTD1
                    | CODEC_ZSTD3
                    | CODEC_ZSTD_HIGH
                    | CODEC_DELTA_U32_ZSTD1
                    | CODEC_SHUFFLE16_ZSTD1
                    | CODEC_SOLID_BYTE
            ),
            _ => false,
        }
    }

    #[test]
    fn codec_allowed_is_the_single_version_code_table() {
        for version in [
            VERSION_RAW,
            VERSION_V1,
            VERSION_V2,
            VERSION_V3,
            4,
            5,
            u16::MAX,
        ] {
            for code in 0..=u8::MAX {
                assert_eq!(
                    codec_allowed(version, code),
                    expected_allowed(version, code),
                    "version {version} code {code}"
                );
            }
        }
        // Explicit boundary cases called out by the audit.
        assert!(codec_allowed(VERSION_RAW, CODEC_RAW));
        assert!(codec_allowed(VERSION_RAW, CODEC_SOLID_BYTE));
        assert!(!codec_allowed(VERSION_RAW, CODEC_ZSTD1));
        assert!(!codec_allowed(VERSION_RAW, CODEC_ZSTD3));
        assert!(!codec_allowed(VERSION_RAW, CODEC_ZSTD_HIGH));
        assert!(!codec_allowed(VERSION_RAW, 4));

        assert!(codec_allowed(VERSION_V1, CODEC_ZSTD3));
        assert!(!codec_allowed(VERSION_V1, CODEC_ZSTD_HIGH));
        assert!(!codec_allowed(VERSION_V1, CODEC_DELTA_U32_ZSTD1));
        assert!(!codec_allowed(VERSION_V1, CODEC_SHUFFLE16_ZSTD1));
        assert!(!codec_allowed(VERSION_V1, 4));

        for version in [VERSION_V2, VERSION_V3] {
            assert!(codec_allowed(version, CODEC_ZSTD_HIGH));
            assert!(codec_allowed(version, CODEC_DELTA_U32_ZSTD1));
            assert!(codec_allowed(version, CODEC_SHUFFLE16_ZSTD1));
            assert!(!codec_allowed(version, 4));
        }

        for version in [4, 5, u16::MAX] {
            for code in 0..=u8::MAX {
                assert!(
                    !codec_allowed(version, code),
                    "version {version} code {code}"
                );
            }
        }
    }

    #[test]
    fn native_version_zero_uses_the_shared_code_table() {
        assert_eq!(
            decode_native(CODEC_ZSTD1, &[1], 1).unwrap_err().kind(),
            ErrorKind::UnknownCodec
        );
        assert_eq!(
            decode_native(CODEC_ZSTD_HIGH, &[1], 1).unwrap_err().kind(),
            ErrorKind::UnknownCodec
        );
        assert_eq!(
            decode_native(4, &[1], 1).unwrap_err().kind(),
            ErrorKind::UnknownCodec
        );
        assert_eq!(decode_native(CODEC_RAW, &[1, 2], 2).unwrap(), vec![1, 2]);
        assert_eq!(
            decode_native(CODEC_SOLID_BYTE, &[9], 3).unwrap(),
            vec![9, 9, 9]
        );
    }
}
