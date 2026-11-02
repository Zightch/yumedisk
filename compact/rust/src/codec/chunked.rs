use crate::error::CompactError;
use crate::wire::{
    CHUNK_FLAG_STORED, CHUNKED_FLATE_CHUNK_HEADER_BYTES, CHUNKED_FLATE_CHUNK_SIZES,
    CHUNKED_FLATE_HEADER_BYTES, CHUNKED_FLATE_VERSION,
};

use super::flate_codec::FlateContext;

/// 分块 flate 的编码开销上界：每块 3 字节头，body 头固定 5 字节。
fn max_body_len(raw_len: usize, chunk_size: usize) -> usize {
    let chunk_count = raw_len.div_ceil(chunk_size);
    raw_len + chunk_count * CHUNKED_FLATE_CHUNK_HEADER_BYTES + CHUNKED_FLATE_HEADER_BYTES
}

/// 编码一个分块 raw deflate body。
///
/// 每块独立压缩；压缩后没有变小的块按原字节保存。body 布局见
/// `compact/docs/wire-format.md`。
pub(crate) fn encode(
    flate: &mut FlateContext,
    input: &[u8],
    chunk_size: usize,
) -> Result<Vec<u8>, CompactError> {
    if input.is_empty() {
        return Err(CompactError::EmptyInput);
    }
    if !CHUNKED_FLATE_CHUNK_SIZES.contains(&chunk_size) {
        let reported = u16::try_from(chunk_size).unwrap_or(u16::MAX);
        return Err(CompactError::InvalidChunkSize(reported));
    }

    let chunk_count = input.len().div_ceil(chunk_size);
    let mut body = Vec::with_capacity(max_body_len(input.len(), chunk_size));
    body.push(CHUNKED_FLATE_VERSION);
    body.extend_from_slice(&(chunk_size as u16).to_le_bytes());
    body.extend_from_slice(&(chunk_count as u16).to_le_bytes());

    for chunk in input.chunks(chunk_size) {
        let compressed = flate.compress(chunk)?;
        let (flags, payload) = if compressed.len() < chunk.len() {
            (0, compressed)
        } else {
            (CHUNK_FLAG_STORED, chunk.to_vec())
        };
        let payload_len = u16::try_from(payload.len())
            .map_err(|_| CompactError::BodyTooLarge { len: payload.len() })?;
        body.extend_from_slice(&payload_len.to_le_bytes());
        body.push(flags);
        body.extend_from_slice(&payload);
    }

    Ok(body)
}

/// 解码一个分块 raw deflate body。
pub(crate) fn decode(
    flate: &mut FlateContext,
    body: &[u8],
    expected_len: usize,
) -> Result<Vec<u8>, CompactError> {
    if body.len() < CHUNKED_FLATE_HEADER_BYTES {
        return Err(CompactError::TruncatedBody {
            need: CHUNKED_FLATE_HEADER_BYTES,
            actual: body.len(),
        });
    }
    if body[0] != CHUNKED_FLATE_VERSION {
        return Err(CompactError::UnsupportedChunkedVersion(body[0]));
    }

    let chunk_size = u16::from_le_bytes([body[1], body[2]]) as usize;
    if !CHUNKED_FLATE_CHUNK_SIZES.contains(&chunk_size) {
        return Err(CompactError::InvalidChunkSize(chunk_size as u16));
    }
    let declared_count = u16::from_le_bytes([body[3], body[4]]);
    let expected_count = expected_len.div_ceil(chunk_size) as u16;
    if declared_count != expected_count {
        return Err(CompactError::InvalidChunkCount {
            declared: declared_count,
            expected: expected_count,
        });
    }

    let mut output = Vec::with_capacity(expected_len);
    let mut position = CHUNKED_FLATE_HEADER_BYTES;
    let mut remaining = expected_len;

    for _ in 0..declared_count {
        let chunk_len = remaining.min(chunk_size);
        if position + CHUNKED_FLATE_CHUNK_HEADER_BYTES > body.len() {
            return Err(CompactError::TruncatedBody {
                need: position + CHUNKED_FLATE_CHUNK_HEADER_BYTES,
                actual: body.len(),
            });
        }
        let payload_len = u16::from_le_bytes([body[position], body[position + 1]]) as usize;
        let flags = body[position + 2];
        position += CHUNKED_FLATE_CHUNK_HEADER_BYTES;
        if flags & !CHUNK_FLAG_STORED != 0 {
            return Err(CompactError::InvalidChunkFlags(flags));
        }

        let end = position
            .checked_add(payload_len)
            .ok_or(CompactError::DecompressFailed)?;
        if end > body.len() {
            return Err(CompactError::TruncatedBody {
                need: end,
                actual: body.len(),
            });
        }
        let payload = &body[position..end];
        position = end;

        if flags & CHUNK_FLAG_STORED != 0 {
            if payload_len != chunk_len {
                return Err(CompactError::LengthMismatch {
                    expected: chunk_len,
                    actual: payload_len,
                });
            }
            output.extend_from_slice(payload);
        } else {
            if payload_len > chunk_len {
                return Err(CompactError::BodyTooLarge { len: payload_len });
            }
            let (chunk, consumed) = flate.decompress_stream(payload, chunk_len)?;
            if consumed != payload_len {
                return Err(CompactError::TrailingBytes {
                    remaining: payload_len - consumed,
                });
            }
            output.extend_from_slice(&chunk);
        }
        remaining -= chunk_len;
    }

    if position != body.len() {
        return Err(CompactError::TrailingBytes {
            remaining: body.len() - position,
        });
    }
    if output.len() != expected_len {
        return Err(CompactError::LengthMismatch {
            expected: expected_len,
            actual: output.len(),
        });
    }
    Ok(output)
}
