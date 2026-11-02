use zstd::bulk::{Compressor, Decompressor};

use crate::error::CompactError;

const LEVELS: [i32; 3] = [1, 3, crate::wire::ZSTD_HIGH_LEVEL];

/// 复用 zstd 上下文。一次只服务一个调用，调用方负责按线程或按连接持有。
pub(crate) struct ZstdContext {
    encoders: [Option<Compressor<'static>>; LEVELS.len()],
    decoder: Decompressor<'static>,
}

impl ZstdContext {
    pub(crate) fn new() -> Result<Self, CompactError> {
        let decoder = Decompressor::new().map_err(|_| CompactError::EncoderUnavailable)?;
        Ok(Self {
            encoders: [None, None, None],
            decoder,
        })
    }

    pub(crate) fn encode(&mut self, level: i32, input: &[u8]) -> Result<Vec<u8>, CompactError> {
        let slot = LEVELS
            .iter()
            .position(|candidate| *candidate == level)
            .ok_or(CompactError::EncoderUnavailable)?;
        if self.encoders[slot].is_none() {
            self.encoders[slot] =
                Some(Compressor::new(level).map_err(|_| CompactError::EncoderUnavailable)?);
        }
        self.encoders[slot]
            .as_mut()
            .expect("encoder was just initialized")
            .compress(input)
            .map_err(|_| CompactError::EncoderUnavailable)
    }

    pub(crate) fn decode(
        &mut self,
        body: &[u8],
        expected_len: usize,
    ) -> Result<Vec<u8>, CompactError> {
        if body.is_empty() {
            return Err(CompactError::DecompressFailed);
        }
        let frame_len = zstd::zstd_safe::find_frame_compressed_size(body)
            .map_err(|_| CompactError::DecompressFailed)?;
        if frame_len != body.len() {
            return Err(CompactError::TrailingBytes {
                remaining: body.len().saturating_sub(frame_len),
            });
        }
        let decoded = self
            .decoder
            .decompress(body, expected_len)
            .map_err(|_| CompactError::DecompressFailed)?;
        if decoded.len() != expected_len {
            return Err(CompactError::LengthMismatch {
                expected: expected_len,
                actual: decoded.len(),
            });
        }
        Ok(decoded)
    }
}
