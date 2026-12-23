//! In-memory compact codec over protocol versions 1, 2 and 3.
//!
//! Version 0 raw/solid is handled natively by endpoints; helpers in
//! [`crate::wire`] provide its constants and bounds checks.

use crate::CompactSession;
use crate::error::{ErrorKind, Result, error};
use crate::policy::{analyze, classify_feature, classify_mixed, static_code};
use crate::transform::{delta_u32, shuffle16, undelta_u32, unshuffle16};
use crate::wire::{
    CODEC_DELTA_U32_ZSTD1, CODEC_RAW, CODEC_SHUFFLE16_ZSTD1, CODEC_SOLID_BYTE, CODEC_ZSTD_HIGH,
    CODEC_ZSTD1, CODEC_ZSTD3, VERSION_V1, VERSION_V2, VERSION_V3, ZSTD_HIGH_LEVEL, codec_allowed,
    decode_uncompressed, is_solid_byte, meets_savings_floor, validate_decode_shape, validate_input,
    validate_supported_version,
};

impl CompactSession {
    /// Encode using the negotiated version. Unknown bandwidth uses the
    /// static table's minimax column. Raw and solid never acquire a context.
    pub fn encode(&self, version: u16, input: &[u8], gbps: Option<f64>) -> Result<(u8, Vec<u8>)> {
        validate_supported_version(version)?;
        validate_input(input)?;
        if is_solid_byte(input) {
            return Ok((CODEC_SOLID_BYTE, vec![input[0]]));
        }
        let gbps = gbps.unwrap_or_default();
        let (transform, code) = match version {
            _ if input.is_empty() => (None, CODEC_RAW),
            VERSION_V1 => (
                None,
                match input.len() {
                    0..1024 => CODEC_RAW,
                    1024..4096 => CODEC_ZSTD1,
                    _ => CODEC_ZSTD3,
                },
            ),
            // Only cache-off v2 has the high-bandwidth raw escape.
            VERSION_V2
                if input.len() <= 8192
                    && gbps.is_finite()
                    && gbps >= crate::policy::STATIC_GBPS_ONE =>
            {
                (None, CODEC_RAW)
            }
            VERSION_V2 | VERSION_V3 => static_candidates(input, gbps),
            _ => unreachable!("validated version"),
        };
        for candidate in transform.into_iter().chain([code]) {
            if candidate == CODEC_RAW {
                break;
            }
            if let Some(body) = candidate_body(self.compress(candidate, input), input.len())? {
                return Ok((candidate, body));
            }
        }
        Ok((CODEC_RAW, input.to_vec()))
    }

    // Callers validate input once. The policy checks savings before copying raw;
    // bench direct encoding checks the wire limit without applying a savings floor.
    pub(crate) fn compress(&self, code: u8, input: &[u8]) -> Result<Vec<u8>> {
        self.with_context(|ctx| match code {
            CODEC_ZSTD1 => ctx.compress(1, input),
            CODEC_ZSTD3 => ctx.compress(3, input),
            CODEC_ZSTD_HIGH => ctx.compress(ZSTD_HIGH_LEVEL, input),
            CODEC_DELTA_U32_ZSTD1 => ctx.compress(1, &delta_u32(input)?),
            CODEC_SHUFFLE16_ZSTD1 => ctx.compress(1, &shuffle16(input)?),
            _ => error(
                ErrorKind::UnknownCodec,
                format!("unknown compression code {code}"),
            ),
        })
    }

    /// Decode a body that was encoded under `version`.
    pub fn decode(
        &self,
        version: u16,
        code: u8,
        body: &[u8],
        expected_len: usize,
    ) -> Result<Vec<u8>> {
        validate_supported_version(version)?;
        if !codec_allowed(version, code) {
            return error(
                ErrorKind::UnknownCodec,
                format!("version {version} does not allow code {code}"),
            );
        }
        validate_decode_shape(body, expected_len)?;
        if matches!(code, CODEC_RAW | CODEC_SOLID_BYTE) {
            return decode_uncompressed(code, body, expected_len);
        }
        let decoded = self.with_context(|ctx| ctx.decompress_exact(body, expected_len))?;
        match code {
            CODEC_DELTA_U32_ZSTD1 => undelta_u32(&decoded),
            CODEC_SHUFFLE16_ZSTD1 => unshuffle16(&decoded),
            _ => Ok(decoded),
        }
    }
}

fn static_candidates(input: &[u8], gbps: f64) -> (Option<u8>, u8) {
    let features = analyze(input);
    let payload = classify_mixed(input, Some(&features));
    let feature = classify_feature(features);
    let transform = if feature.is_table() {
        Some(CODEC_DELTA_U32_ZSTD1)
    } else if feature.is_audio() {
        Some(CODEC_SHUFFLE16_ZSTD1)
    } else {
        None
    };
    (transform, static_code(payload, feature, input.len(), gbps))
}

/// Decide whether a compressed candidate is usable.
///
/// `Some(body)` keeps the compressed body. `None` means the candidate is not
/// applicable (savings floor fell back to raw, or a transform rejected the
/// input alignment) and the caller may try the next strategy or raw. Any real
/// encoder failure, such as `EncoderUnavailable`, is returned instead of being
/// swallowed into raw.
fn candidate_body(result: Result<Vec<u8>>, raw_len: usize) -> Result<Option<Vec<u8>>> {
    match result {
        Ok(body) if meets_savings_floor(raw_len, body.len()) => Ok(Some(body)),
        Ok(_) => Ok(None),
        Err(err) if err.kind() == ErrorKind::InvalidTransform => Ok(None),
        Err(err) => Err(err),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::error::CompactError;

    #[test]
    fn candidate_body_keeps_compressed_and_falls_back_only_for_policy() {
        assert_eq!(
            candidate_body(Ok(vec![1, 2]), 66).unwrap(),
            Some(vec![1, 2])
        );
        assert_eq!(candidate_body(Ok(vec![1, 2]), 65).unwrap(), None);
        assert_eq!(candidate_body(Ok(vec![1, 2, 3, 4]), 4).unwrap(), None);
        assert_eq!(
            candidate_body(
                Err(CompactError::new(
                    ErrorKind::InvalidTransform,
                    "misaligned input"
                )),
                4
            )
            .unwrap(),
            None
        );
        let error = candidate_body(
            Err(CompactError::new(
                ErrorKind::EncoderUnavailable,
                "zstd unavailable",
            )),
            4,
        )
        .unwrap_err();
        assert_eq!(error.kind(), ErrorKind::EncoderUnavailable);
        let error = candidate_body(
            Err(CompactError::new(ErrorKind::RawTooLarge, "too large")),
            4,
        )
        .unwrap_err();
        assert_eq!(error.kind(), ErrorKind::RawTooLarge);
    }
}
