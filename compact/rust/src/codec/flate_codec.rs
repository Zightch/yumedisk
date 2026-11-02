use flate2::{Compress, Compression, Decompress, FlushCompress, FlushDecompress, Status};

use crate::error::CompactError;

/// 复用 raw deflate 上下文（不带 zlib 头）。
pub(crate) struct FlateContext {
    compressor: Compress,
    decompressor: Decompress,
}

impl FlateContext {
    pub(crate) fn new() -> Self {
        Self {
            compressor: Compress::new(Compression::best(), false),
            decompressor: Decompress::new(false),
        }
    }

    /// 压缩一个独立的 raw deflate 流。
    pub(crate) fn compress(&mut self, input: &[u8]) -> Result<Vec<u8>, CompactError> {
        self.compressor.reset();
        // deflate 的最坏情况开销远小于 raw 长度的 1/8；多留一些避免二次扩容。
        let mut output = Vec::with_capacity(input.len() + input.len() / 8 + 128);
        let mut consumed = 0usize;
        loop {
            let before_input = consumed;
            let before_output = output.len();
            let status = self
                .compressor
                .compress_vec(&input[consumed..], &mut output, FlushCompress::Finish)
                .map_err(|_| CompactError::EncoderUnavailable)?;
            consumed = self.compressor.total_in() as usize;
            if status == Status::StreamEnd {
                break;
            }
            if consumed == before_input && output.len() == before_output {
                return Err(CompactError::EncoderUnavailable);
            }
            output.reserve(128);
        }
        Ok(output)
    }

    /// 解压一个 raw deflate 流，返回结果和消耗的输入字节数。
    ///
    /// 分块格式依赖返回的消耗长度来定位下一块。
    pub(crate) fn decompress_stream(
        &mut self,
        input: &[u8],
        expected_len: usize,
    ) -> Result<(Vec<u8>, usize), CompactError> {
        self.decompressor.reset(false);
        let mut output = vec![0u8; expected_len];
        let mut produced = 0usize;
        let mut consumed = 0usize;

        loop {
            let before_input = consumed;
            let before_output = produced;
            let status = self
                .decompressor
                .decompress(
                    &input[consumed..],
                    &mut output[produced..],
                    FlushDecompress::Finish,
                )
                .map_err(|_| CompactError::DecompressFailed)?;
            consumed = self.decompressor.total_in() as usize;
            produced = self.decompressor.total_out() as usize;

            if status == Status::StreamEnd {
                break;
            }
            if produced == expected_len {
                return Err(CompactError::OutputTooLarge {
                    limit: expected_len,
                });
            }
            if consumed == before_input && produced == before_output {
                return Err(CompactError::DecompressFailed);
            }
        }

        if produced != expected_len {
            return Err(CompactError::LengthMismatch {
                expected: expected_len,
                actual: produced,
            });
        }
        Ok((output, consumed))
    }
}
