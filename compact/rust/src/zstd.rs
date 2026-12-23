//! Reusable zstd encoder/decoder contexts and frame-boundary validation.

use zstd::bulk::Compressor;
use zstd::zstd_safe::{self, DCtx, DParameter, InBuffer, OutBuffer, ResetDirective};

use crate::error::{CompactError, ErrorKind, Result, error};
use crate::wire::{MAX_RAW_BYTES, ZSTD_HIGH_LEVEL};

const ZSTD_MAGIC: u32 = 0xFD2F_B528;
const MAX_WINDOW_LOG: u32 = 16; // 64 KiB

/// Reusable zstd contexts for levels 1, 3 and 10 and the shared decoder.
pub(crate) struct ZstdContext {
    compressor_level1: Option<Compressor<'static>>,
    compressor_level3: Option<Compressor<'static>>,
    compressor_level10: Option<Compressor<'static>>,
    decompressor: DCtx<'static>,
}

impl ZstdContext {
    pub(crate) fn new() -> Result<Self> {
        let mut decompressor = DCtx::try_create().ok_or_else(|| {
            CompactError::new(ErrorKind::EncoderUnavailable, "create zstd decoder")
        })?;
        decompressor
            .set_parameter(DParameter::WindowLogMax(MAX_WINDOW_LOG))
            .map_err(|code| {
                CompactError::new(
                    ErrorKind::EncoderUnavailable,
                    format!(
                        "configure zstd decoder: {}",
                        zstd_safe::get_error_name(code)
                    ),
                )
            })?;
        Ok(Self {
            compressor_level1: None,
            compressor_level3: None,
            compressor_level10: None,
            decompressor,
        })
    }

    pub(crate) fn compress(&mut self, level: i32, input: &[u8]) -> Result<Vec<u8>> {
        let slot = match level {
            1 => &mut self.compressor_level1,
            3 => &mut self.compressor_level3,
            ZSTD_HIGH_LEVEL => &mut self.compressor_level10,
            _ => {
                return error(
                    ErrorKind::EncoderUnavailable,
                    format!("unsupported zstd level {level}"),
                );
            }
        };
        if slot.is_none() {
            let mut compressor = Compressor::new(level).map_err(|err| {
                CompactError::new(
                    ErrorKind::EncoderUnavailable,
                    format!("create zstd encoder level {level}: {err}"),
                )
            })?;
            compressor.window_log(MAX_WINDOW_LOG).map_err(|err| {
                CompactError::new(
                    ErrorKind::EncoderUnavailable,
                    format!("configure zstd encoder window: {err}"),
                )
            })?;
            *slot = Some(compressor);
        }
        let compressor = slot.as_mut().expect("compressor initialized");
        compressor.compress(input).map_err(|err| {
            CompactError::new(
                ErrorKind::EncoderUnavailable,
                format!("zstd encode level {level}: {err}"),
            )
        })
    }

    /// Decode one complete zstd frame and enforce the protocol length cap.
    pub(crate) fn decompress_exact(&mut self, body: &[u8], expected_len: usize) -> Result<Vec<u8>> {
        validate_frame(body)?;
        // Reset even after a failed frame. Streaming stops at frame boundaries
        // and distinguishes a full destination from malformed input without
        // matching translated error strings.
        let mut decoded = Vec::with_capacity(expected_len);
        let mut input = InBuffer::around(body);
        let mut output = OutBuffer::around(&mut decoded);
        self.decompressor
            .reset(ResetDirective::SessionOnly)
            .map_err(decode_error)?;
        loop {
            let before = (input.pos, output.pos());
            let hint = self
                .decompressor
                .decompress_stream(&mut output, &mut input)
                .map_err(decode_error)?;
            if hint == 0 {
                break;
            }
            if output.pos() == expected_len {
                return error(
                    ErrorKind::OutputTooLarge,
                    format!("decoded output exceeds {expected_len} bytes"),
                );
            }
            if before == (input.pos, output.pos()) {
                return error(ErrorKind::DecompressFailed, "incomplete zstd frame");
            }
        }
        if decoded.len() != expected_len {
            return error(
                ErrorKind::LengthMismatch,
                format!(
                    "decoded length is {}, expected {expected_len}",
                    decoded.len()
                ),
            );
        }
        Ok(decoded)
    }
}

fn decode_error(code: usize) -> CompactError {
    CompactError::new(
        ErrorKind::DecompressFailed,
        format!("zstd decode: {}", zstd_safe::get_error_name(code)),
    )
}

// libzstd also accepts skippable and concatenated frames. The wire format
// requires exactly one standard frame, with a window of at most 64 KiB.
fn validate_frame(body: &[u8]) -> Result<()> {
    let invalid = || {
        CompactError::new(
            ErrorKind::DecompressFailed,
            "invalid or truncated zstd frame",
        )
    };
    if !body.starts_with(&ZSTD_MAGIC.to_le_bytes()) {
        return Err(invalid());
    }
    let len = zstd_safe::find_frame_compressed_size(body).map_err(|_| invalid())?;
    if len != body.len() {
        return error(
            ErrorKind::TrailingBytes,
            format!("compressed stream has {} trailing bytes", body.len() - len),
        );
    }
    // A single segment uses its content size as the window. Otherwise
    // window descriptors increase monotonically from 1 KiB in eighths.
    let single_segment = body[4] & 0x20 != 0;
    let oversized = if single_segment {
        zstd_safe::get_frame_content_size(body)
            .map_err(|_| invalid())?
            .ok_or_else(invalid)?
            > MAX_RAW_BYTES as u64
    } else {
        u32::from(body[5]) > (MAX_WINDOW_LOG - 10) << 3
    };
    if oversized {
        return Err(invalid());
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn unknown_size_window_limit_and_failed_frame_reuse() {
        let mut ctx = ZstdContext::new().unwrap();
        // One final raw block, no content-size field, exactly 64 KiB window.
        let mut frame = [0x28, 0xb5, 0x2f, 0xfd, 0, 0x30, 17, 0, 0, 1, 2];
        assert_eq!(
            ctx.decompress_exact(&frame, 1).unwrap_err().kind(),
            ErrorKind::OutputTooLarge
        );
        frame[5] += 1;
        assert_eq!(
            ctx.decompress_exact(&frame, 2).unwrap_err().kind(),
            ErrorKind::DecompressFailed
        );
        frame[5] -= 1;
        assert_eq!(
            ctx.decompress_exact(&[0x50, 0x2a, 0x4d, 0x18, 0, 0, 0, 0], 1)
                .unwrap_err()
                .kind(),
            ErrorKind::DecompressFailed
        );
        let mut corrupt = frame.to_vec();
        corrupt[4] |= 4; // content checksum flag
        corrupt.extend_from_slice(&[0; 4]);
        assert_eq!(
            ctx.decompress_exact(&corrupt, 2).unwrap_err().kind(),
            ErrorKind::DecompressFailed
        );
        assert_eq!(ctx.decompress_exact(&frame, 2).unwrap(), [1, 2]);
    }
}
