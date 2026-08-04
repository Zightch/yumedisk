use std::io;
use std::io::Read;
use std::io::Write;

use crc32fast::hash;
use thiserror::Error;

use super::EVENT_SCHEMA_MAJOR;
use super::EVENT_SCHEMA_MINOR;
use super::EventCodecError;
use super::EventRecord;
use super::SessionId;

pub const EVENT_FILE_FORMAT_MAJOR: u16 = 1;
pub const EVENT_FILE_FORMAT_MINOR: u16 = 0;
const EVENT_FILE_MAGIC: [u8; 8] = *b"YDDREVT\0";
pub(crate) const EVENT_FILE_HEADER_BYTES: usize = 56;
const CHUNK_MAGIC: [u8; 4] = *b"YCHK";
const CHUNK_FORMAT_VERSION: u16 = 1;
pub(crate) const CHUNK_HEADER_BYTES: usize = 32;
pub(crate) const MAX_CHUNK_PAYLOAD_BYTES: usize = 8 * 1024 * 1024;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct EventFileHeader {
    pub session_id: SessionId,
    pub session_generation: u64,
    pub clock_frequency_hz: u64,
}

impl EventFileHeader {
    pub const fn new(
        session_id: SessionId,
        session_generation: u64,
        clock_frequency_hz: u64,
    ) -> Self {
        Self {
            session_id,
            session_generation,
            clock_frequency_hz,
        }
    }
}

#[derive(Debug, PartialEq, Eq)]
pub struct EventFileReadback {
    pub header: EventFileHeader,
    pub events: Vec<EventRecord>,
    pub chunks_read: u64,
    pub truncated_tail: bool,
}

pub struct EventFileWriter<W> {
    writer: W,
    header: EventFileHeader,
    next_chunk_sequence: u64,
    bytes_written: u64,
}

impl<W: Write> EventFileWriter<W> {
    pub fn new(mut writer: W, header: EventFileHeader) -> Result<Self, EventFileError> {
        writer.write_all(&encode_file_header(header))?;
        Ok(Self {
            writer,
            header,
            next_chunk_sequence: 0,
            bytes_written: EVENT_FILE_HEADER_BYTES as u64,
        })
    }

    pub fn write_chunk(&mut self, events: &[EventRecord]) -> Result<u64, EventFileError> {
        if events.is_empty() {
            return Err(EventFileError::EmptyChunk);
        }

        let estimated_bytes = events.iter().try_fold(0usize, |total, event| {
            total.checked_add(event.encoded_len())
        });
        let Some(estimated_bytes) = estimated_bytes else {
            return Err(EventFileError::ChunkTooLarge {
                size: usize::MAX,
                maximum: MAX_CHUNK_PAYLOAD_BYTES,
            });
        };
        if estimated_bytes > MAX_CHUNK_PAYLOAD_BYTES {
            return Err(EventFileError::ChunkTooLarge {
                size: estimated_bytes,
                maximum: MAX_CHUNK_PAYLOAD_BYTES,
            });
        }

        let mut payload = Vec::with_capacity(estimated_bytes);
        for event in events {
            if event.header.session_generation != self.header.session_generation {
                return Err(EventFileError::SessionGenerationMismatch {
                    event: event.header.session_generation,
                    file: self.header.session_generation,
                });
            }
            event.encode_into(&mut payload)?;
        }

        let payload_bytes =
            u32::try_from(payload.len()).map_err(|_| EventFileError::ChunkTooLarge {
                size: payload.len(),
                maximum: MAX_CHUNK_PAYLOAD_BYTES,
            })?;
        let event_count =
            u32::try_from(events.len()).map_err(|_| EventFileError::TooManyEvents {
                count: events.len(),
            })?;
        let chunk_header = encode_chunk_header(
            self.next_chunk_sequence,
            payload_bytes,
            event_count,
            hash(&payload),
        );
        self.writer.write_all(&chunk_header)?;
        self.writer.write_all(&payload)?;
        self.next_chunk_sequence = self.next_chunk_sequence.wrapping_add(1);
        let written = CHUNK_HEADER_BYTES as u64 + u64::from(payload_bytes);
        self.bytes_written = self.bytes_written.saturating_add(written);
        Ok(written)
    }

    pub fn flush(&mut self) -> Result<(), EventFileError> {
        self.writer.flush()?;
        Ok(())
    }

    pub fn get_ref(&self) -> &W {
        &self.writer
    }

    pub fn bytes_written(&self) -> u64 {
        self.bytes_written
    }

    pub fn chunks_written(&self) -> u64 {
        self.next_chunk_sequence
    }

    pub fn into_inner(mut self) -> Result<W, EventFileError> {
        self.flush()?;
        Ok(self.writer)
    }
}

pub(crate) fn encoded_chunk_bytes(events: &[EventRecord]) -> Result<u64, EventFileError> {
    if events.is_empty() {
        return Err(EventFileError::EmptyChunk);
    }
    let payload_bytes = events.iter().try_fold(0usize, |total, event| {
        total.checked_add(event.encoded_len())
    });
    let Some(payload_bytes) = payload_bytes else {
        return Err(EventFileError::ChunkTooLarge {
            size: usize::MAX,
            maximum: MAX_CHUNK_PAYLOAD_BYTES,
        });
    };
    if payload_bytes > MAX_CHUNK_PAYLOAD_BYTES {
        return Err(EventFileError::ChunkTooLarge {
            size: payload_bytes,
            maximum: MAX_CHUNK_PAYLOAD_BYTES,
        });
    }
    Ok(CHUNK_HEADER_BYTES as u64 + payload_bytes as u64)
}

pub fn read_event_file<R: Read>(mut reader: R) -> Result<EventFileReadback, EventFileError> {
    let mut file_header = [0u8; EVENT_FILE_HEADER_BYTES];
    reader.read_exact(&mut file_header)?;
    let header = decode_file_header(&file_header)?;
    let mut events = Vec::new();
    let mut expected_chunk_sequence = 0u64;
    let mut truncated_tail = false;

    loop {
        let mut chunk_header = [0u8; CHUNK_HEADER_BYTES];
        match read_optional_exact(&mut reader, &mut chunk_header)? {
            OptionalRead::End => break,
            OptionalRead::Truncated => {
                truncated_tail = true;
                break;
            }
            OptionalRead::Complete => {}
        }

        let decoded = decode_chunk_header(&chunk_header)?;
        if decoded.sequence != expected_chunk_sequence {
            return Err(EventFileError::UnexpectedChunkSequence {
                found: decoded.sequence,
                expected: expected_chunk_sequence,
            });
        }
        let payload_bytes = decoded.payload_bytes as usize;
        if payload_bytes > MAX_CHUNK_PAYLOAD_BYTES {
            return Err(EventFileError::ChunkTooLarge {
                size: payload_bytes,
                maximum: MAX_CHUNK_PAYLOAD_BYTES,
            });
        }
        let mut payload = vec![0u8; payload_bytes];
        match read_optional_exact(&mut reader, &mut payload)? {
            OptionalRead::Complete => {}
            OptionalRead::End | OptionalRead::Truncated => {
                truncated_tail = true;
                break;
            }
        }
        let actual_checksum = hash(&payload);
        if actual_checksum != decoded.checksum {
            return Err(EventFileError::ChecksumMismatch {
                chunk_sequence: decoded.sequence,
                expected: decoded.checksum,
                actual: actual_checksum,
            });
        }

        let mut offset = 0usize;
        let first_event_index = events.len();
        while offset < payload.len() {
            let (event, consumed) = EventRecord::decode(&payload[offset..])?;
            if event.header.session_generation != header.session_generation {
                return Err(EventFileError::SessionGenerationMismatch {
                    event: event.header.session_generation,
                    file: header.session_generation,
                });
            }
            offset += consumed;
            events.push(event);
        }
        let decoded_event_count = events.len() - first_event_index;
        if decoded_event_count != decoded.event_count as usize {
            return Err(EventFileError::EventCountMismatch {
                chunk_sequence: decoded.sequence,
                declared: decoded.event_count as usize,
                decoded: decoded_event_count,
            });
        }
        expected_chunk_sequence = expected_chunk_sequence.wrapping_add(1);
    }

    Ok(EventFileReadback {
        header,
        events,
        chunks_read: expected_chunk_sequence,
        truncated_tail,
    })
}

#[derive(Debug, Error)]
pub enum EventFileError {
    #[error("YDDR event file I/O failed: {0}")]
    Io(#[from] io::Error),
    #[error("YDDR event codec failed: {0}")]
    Event(#[from] EventCodecError),
    #[error("invalid YDDR event file magic")]
    InvalidFileMagic,
    #[error("unsupported YDDR event file format: major={major}, minor={minor}")]
    UnsupportedFileFormat { major: u16, minor: u16 },
    #[error("invalid YDDR event file header length: {0}")]
    InvalidFileHeaderLength(u16),
    #[error("unsupported YDDR event schema in file: major={major}, minor={minor}")]
    UnsupportedEventSchema { major: u16, minor: u16 },
    #[error("YDDR event file reserved field is not zero: {0}")]
    FileReservedFieldNotZero(u32),
    #[error("invalid YDDR chunk magic")]
    InvalidChunkMagic,
    #[error("unsupported YDDR chunk format version: {0}")]
    UnsupportedChunkFormat(u16),
    #[error("YDDR chunk reserved field is not zero: {0}")]
    ChunkReservedFieldNotZero(u32),
    #[error("YDDR chunk is empty")]
    EmptyChunk,
    #[error("YDDR chunk is too large: size={size}, maximum={maximum}")]
    ChunkTooLarge { size: usize, maximum: usize },
    #[error("too many events in one YDDR chunk: {count}")]
    TooManyEvents { count: usize },
    #[error("YDDR event session generation mismatch: event={event}, file={file}")]
    SessionGenerationMismatch { event: u64, file: u64 },
    #[error("unexpected YDDR chunk sequence: found={found}, expected={expected}")]
    UnexpectedChunkSequence { found: u64, expected: u64 },
    #[error(
        "YDDR chunk checksum mismatch: chunk={chunk_sequence}, expected={expected}, actual={actual}"
    )]
    ChecksumMismatch {
        chunk_sequence: u64,
        expected: u32,
        actual: u32,
    },
    #[error(
        "YDDR event count mismatch: chunk={chunk_sequence}, declared={declared}, decoded={decoded}"
    )]
    EventCountMismatch {
        chunk_sequence: u64,
        declared: usize,
        decoded: usize,
    },
}

struct DecodedChunkHeader {
    sequence: u64,
    payload_bytes: u32,
    event_count: u32,
    checksum: u32,
}

enum OptionalRead {
    End,
    Complete,
    Truncated,
}

fn encode_file_header(header: EventFileHeader) -> [u8; EVENT_FILE_HEADER_BYTES] {
    let mut bytes = [0u8; EVENT_FILE_HEADER_BYTES];
    bytes[0..8].copy_from_slice(&EVENT_FILE_MAGIC);
    bytes[8..10].copy_from_slice(&EVENT_FILE_FORMAT_MAJOR.to_le_bytes());
    bytes[10..12].copy_from_slice(&EVENT_FILE_FORMAT_MINOR.to_le_bytes());
    bytes[12..14].copy_from_slice(&EVENT_SCHEMA_MAJOR.to_le_bytes());
    bytes[14..16].copy_from_slice(&EVENT_SCHEMA_MINOR.to_le_bytes());
    bytes[16..18].copy_from_slice(&(EVENT_FILE_HEADER_BYTES as u16).to_le_bytes());
    bytes[18..20].copy_from_slice(&0u16.to_le_bytes());
    bytes[20..24].copy_from_slice(&0u32.to_le_bytes());
    bytes[24..32].copy_from_slice(&header.session_generation.to_le_bytes());
    bytes[32..40].copy_from_slice(&header.session_id.high().to_le_bytes());
    bytes[40..48].copy_from_slice(&header.session_id.low().to_le_bytes());
    bytes[48..56].copy_from_slice(&header.clock_frequency_hz.to_le_bytes());
    bytes
}

fn decode_file_header(
    bytes: &[u8; EVENT_FILE_HEADER_BYTES],
) -> Result<EventFileHeader, EventFileError> {
    if bytes[0..8] != EVENT_FILE_MAGIC {
        return Err(EventFileError::InvalidFileMagic);
    }
    let format_major = read_u16(bytes, 8);
    let format_minor = read_u16(bytes, 10);
    if format_major != EVENT_FILE_FORMAT_MAJOR || format_minor > EVENT_FILE_FORMAT_MINOR {
        return Err(EventFileError::UnsupportedFileFormat {
            major: format_major,
            minor: format_minor,
        });
    }
    let schema_major = read_u16(bytes, 12);
    let schema_minor = read_u16(bytes, 14);
    if schema_major != EVENT_SCHEMA_MAJOR || schema_minor > EVENT_SCHEMA_MINOR {
        return Err(EventFileError::UnsupportedEventSchema {
            major: schema_major,
            minor: schema_minor,
        });
    }
    let header_bytes = read_u16(bytes, 16);
    if header_bytes as usize != EVENT_FILE_HEADER_BYTES {
        return Err(EventFileError::InvalidFileHeaderLength(header_bytes));
    }
    let flags = read_u16(bytes, 18);
    let reserved = read_u32(bytes, 20);
    if flags != 0 || reserved != 0 {
        return Err(EventFileError::FileReservedFieldNotZero(
            u32::from(flags) | reserved,
        ));
    }
    Ok(EventFileHeader {
        session_generation: read_u64(bytes, 24),
        session_id: SessionId::new(read_u64(bytes, 32), read_u64(bytes, 40)),
        clock_frequency_hz: read_u64(bytes, 48),
    })
}

fn encode_chunk_header(
    sequence: u64,
    payload_bytes: u32,
    event_count: u32,
    checksum: u32,
) -> [u8; CHUNK_HEADER_BYTES] {
    let mut bytes = [0u8; CHUNK_HEADER_BYTES];
    bytes[0..4].copy_from_slice(&CHUNK_MAGIC);
    bytes[4..6].copy_from_slice(&CHUNK_FORMAT_VERSION.to_le_bytes());
    bytes[6..8].copy_from_slice(&0u16.to_le_bytes());
    bytes[8..12].copy_from_slice(&payload_bytes.to_le_bytes());
    bytes[12..16].copy_from_slice(&event_count.to_le_bytes());
    bytes[16..20].copy_from_slice(&checksum.to_le_bytes());
    bytes[20..24].copy_from_slice(&0u32.to_le_bytes());
    bytes[24..32].copy_from_slice(&sequence.to_le_bytes());
    bytes
}

fn decode_chunk_header(
    bytes: &[u8; CHUNK_HEADER_BYTES],
) -> Result<DecodedChunkHeader, EventFileError> {
    if bytes[0..4] != CHUNK_MAGIC {
        return Err(EventFileError::InvalidChunkMagic);
    }
    let version = read_u16(bytes, 4);
    if version != CHUNK_FORMAT_VERSION {
        return Err(EventFileError::UnsupportedChunkFormat(version));
    }
    let flags = read_u16(bytes, 6);
    let reserved = read_u32(bytes, 20);
    if flags != 0 || reserved != 0 {
        return Err(EventFileError::ChunkReservedFieldNotZero(
            u32::from(flags) | reserved,
        ));
    }
    Ok(DecodedChunkHeader {
        payload_bytes: read_u32(bytes, 8),
        event_count: read_u32(bytes, 12),
        checksum: read_u32(bytes, 16),
        sequence: read_u64(bytes, 24),
    })
}

fn read_optional_exact<R: Read>(reader: &mut R, buffer: &mut [u8]) -> io::Result<OptionalRead> {
    let mut offset = 0usize;
    while offset < buffer.len() {
        match reader.read(&mut buffer[offset..]) {
            Ok(0) if offset == 0 => return Ok(OptionalRead::End),
            Ok(0) => return Ok(OptionalRead::Truncated),
            Ok(read) => offset += read,
            Err(error) if error.kind() == io::ErrorKind::Interrupted => {}
            Err(error) => return Err(error),
        }
    }
    Ok(OptionalRead::Complete)
}

fn read_u16(bytes: &[u8], offset: usize) -> u16 {
    u16::from_le_bytes(bytes[offset..offset + 2].try_into().expect("u16 field"))
}

fn read_u32(bytes: &[u8], offset: usize) -> u32 {
    u32::from_le_bytes(bytes[offset..offset + 4].try_into().expect("u32 field"))
}

fn read_u64(bytes: &[u8], offset: usize) -> u64 {
    u64::from_le_bytes(bytes[offset..offset + 8].try_into().expect("u64 field"))
}

#[cfg(test)]
mod tests {
    use std::io::Cursor;

    use super::EventFileHeader;
    use super::EventFileWriter;
    use super::read_event_file;
    use crate::schema::EventHeader;
    use crate::schema::EventRecord;
    use crate::schema::SessionId;
    use crate::schema::provider;

    fn event(generation: u64, sequence: u64, payload: &[u8]) -> EventRecord {
        let mut header = EventHeader::new(provider::CORE, 1);
        header.session_generation = generation;
        header.sequence = sequence;
        EventRecord::new(header, payload.to_vec()).expect("build event")
    }

    #[test]
    fn event_file_round_trips_multiple_chunks() {
        let header = EventFileHeader::new(SessionId::from_u128(7), 11, 10_000_000);
        let mut writer = EventFileWriter::new(Cursor::new(Vec::new()), header).expect("writer");
        writer
            .write_chunk(&[event(11, 1, b"one"), event(11, 2, b"two")])
            .expect("first chunk");
        writer
            .write_chunk(&[event(11, 3, b"three")])
            .expect("second chunk");
        let bytes = writer.into_inner().expect("finish writer").into_inner();

        let readback = read_event_file(Cursor::new(bytes)).expect("read event file");
        assert_eq!(readback.header, header);
        assert_eq!(readback.chunks_read, 2);
        assert!(!readback.truncated_tail);
        assert_eq!(readback.events.len(), 3);
        assert_eq!(readback.events[2].payload, b"three");
    }

    #[test]
    fn event_file_recovers_complete_chunks_before_truncated_tail() {
        let header = EventFileHeader::new(SessionId::from_u128(8), 12, 10_000_000);
        let mut writer = EventFileWriter::new(Cursor::new(Vec::new()), header).expect("writer");
        writer
            .write_chunk(&[event(12, 1, b"complete")])
            .expect("complete chunk");
        writer
            .write_chunk(&[event(12, 2, b"truncated")])
            .expect("tail chunk");
        let mut bytes = writer.into_inner().expect("finish writer").into_inner();
        bytes.truncate(bytes.len() - 5);

        let readback = read_event_file(Cursor::new(bytes)).expect("recover event file");
        assert_eq!(readback.chunks_read, 1);
        assert!(readback.truncated_tail);
        assert_eq!(readback.events.len(), 1);
        assert_eq!(readback.events[0].payload, b"complete");
    }
}
