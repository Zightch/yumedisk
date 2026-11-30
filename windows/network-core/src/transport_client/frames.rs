//! Frame boundary: encode, decode and the incremental decoder.

use std::io::Read;
use std::io::Write;

use super::FRAME_HEADER_BYTES;
use super::MAX_FRAME_PAYLOAD_BYTES;
use super::MIN_FRAME_PAYLOAD_BYTES;
use super::TransportError;
use super::map_io_error_for_read;
use super::map_io_error_for_write;

pub fn read_frame_into<'buffer, R: Read>(
    reader: &mut R,
    buffer: &'buffer mut [u8],
) -> Result<&'buffer [u8], TransportError> {
    let mut header = [0u8; FRAME_HEADER_BYTES];
    reader
        .read_exact(&mut header)
        .map_err(map_io_error_for_read)?;

    let payload_size = u64::from(u32::from_be_bytes(header)) + 1;
    validate_payload_size(payload_size)?;

    if buffer.len() < payload_size as usize {
        return Err(TransportError::BufferTooSmall {
            provided: buffer.len(),
            required: payload_size as usize,
        });
    }

    let payload = &mut buffer[..payload_size as usize];
    reader.read_exact(payload).map_err(map_io_error_for_read)?;
    Ok(payload)
}

pub fn write_frame<W: Write>(writer: &mut W, payload: &[u8]) -> Result<(), TransportError> {
    let frame = encode_frame(payload)?;
    writer.write_all(&frame).map_err(map_io_error_for_write)?;
    writer.flush().map_err(map_io_error_for_write)
}

pub(super) fn encode_frame(payload: &[u8]) -> Result<Vec<u8>, TransportError> {
    validate_payload_size(payload.len() as u64)?;
    let header = u32::try_from(payload.len() - 1)
        .expect("payload length already validated")
        .to_be_bytes();
    let mut frame = Vec::with_capacity(FRAME_HEADER_BYTES + payload.len());
    frame.extend_from_slice(&header);
    frame.extend_from_slice(payload);
    Ok(frame)
}

#[derive(Default)]
pub(super) struct FrameDecoder {
    pub(super) buffered: Vec<u8>,
}

impl FrameDecoder {
    pub(super) fn push(&mut self, bytes: &[u8]) -> Result<Vec<Vec<u8>>, TransportError> {
        self.buffered.extend_from_slice(bytes);
        let mut frames = Vec::new();
        loop {
            if self.buffered.len() < FRAME_HEADER_BYTES {
                break;
            }
            let payload_size = u64::from(u32::from_be_bytes([
                self.buffered[0],
                self.buffered[1],
                self.buffered[2],
                self.buffered[3],
            ])) + 1;
            validate_payload_size(payload_size)?;
            let frame_size = FRAME_HEADER_BYTES + payload_size as usize;
            if self.buffered.len() < frame_size {
                break;
            }
            frames.push(self.buffered[FRAME_HEADER_BYTES..frame_size].to_vec());
            self.buffered.drain(..frame_size);
        }
        Ok(frames)
    }
}

pub(super) fn validate_payload_size(size: u64) -> Result<(), TransportError> {
    if size < MIN_FRAME_PAYLOAD_BYTES as u64 || size > MAX_FRAME_PAYLOAD_BYTES as u64 {
        return Err(TransportError::PayloadOutOfRange {
            size: size as usize,
        });
    }
    Ok(())
}
