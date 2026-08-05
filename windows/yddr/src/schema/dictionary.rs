use std::io;
use std::io::Read;
use std::io::Write;

use crc32fast::hash;
use thiserror::Error;

use super::SessionId;

pub const DICTIONARY_FILE_FORMAT_MAJOR: u16 = 1;
pub const DICTIONARY_FILE_FORMAT_MINOR: u16 = 1;
pub const MAX_DICTIONARY_PAYLOAD_BYTES: usize = 64 * 1024;

const LEGACY_MODULE_PAYLOAD_BYTES: usize = 80;
const MODULE_PAYLOAD_VERSION: u16 = 1;
const MODULE_PAYLOAD_BYTES: usize = 128;

pub mod kind {
    pub const PUBLIC_STRING: u16 = 1;
    pub const SENSITIVE_STRING_HASH: u16 = 2;
    pub const STACK: u16 = 3;
    pub const MODULE: u16 = 4;
}

const FILE_MAGIC: [u8; 8] = *b"YDDRDICT";
pub(crate) const FILE_HEADER_BYTES: usize = 48;
const RECORD_MAGIC: [u8; 4] = *b"DREC";
const RECORD_FORMAT_VERSION: u16 = 1;
pub(crate) const RECORD_HEADER_BYTES: usize = 32;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct DictionaryFileHeader {
    pub session_id: SessionId,
    pub session_generation: u64,
}

impl DictionaryFileHeader {
    pub const fn new(session_id: SessionId, session_generation: u64) -> Self {
        Self {
            session_id,
            session_generation,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DictionaryRecord {
    kind: u16,
    id: u64,
    payload: Vec<u8>,
}

impl DictionaryRecord {
    pub fn public_string(id: u64, value: impl Into<String>) -> Result<Self, DictionaryCodecError> {
        Self::new(kind::PUBLIC_STRING, id, value.into().into_bytes())
    }

    pub fn sensitive_string_hash(
        id: u64,
        hash_bytes: [u8; 32],
    ) -> Result<Self, DictionaryCodecError> {
        Self::new(kind::SENSITIVE_STRING_HASH, id, hash_bytes.to_vec())
    }

    pub fn stack(id: u64, frames: &[u64]) -> Result<Self, DictionaryCodecError> {
        let mut payload = Vec::with_capacity(frames.len().saturating_mul(8));
        for frame in frames {
            payload.extend_from_slice(&frame.to_le_bytes());
        }
        Self::new(kind::STACK, id, payload)
    }

    pub fn module(id: u64, value: ModuleDictionaryValue) -> Result<Self, DictionaryCodecError> {
        let mut payload = vec![0; MODULE_PAYLOAD_BYTES];
        write_u16(&mut payload, 0, MODULE_PAYLOAD_VERSION);
        write_u16(&mut payload, 2, MODULE_PAYLOAD_BYTES as u16);
        write_u32(&mut payload, 4, value.flags);
        write_u64(&mut payload, 8, value.base_address);
        write_u64(&mut payload, 16, value.image_size);
        write_u64(&mut payload, 24, value.image_name_id);
        write_u64(&mut payload, 32, value.pdb_name_id);
        payload[40..72].copy_from_slice(&value.path_hash);
        payload[72..104].copy_from_slice(&value.build_id);
        payload[104..120].copy_from_slice(&value.pdb_guid);
        write_u32(&mut payload, 120, value.pdb_age);
        Self::new(kind::MODULE, id, payload)
    }

    pub fn public_string_value(&self) -> Option<&str> {
        (self.kind == kind::PUBLIC_STRING)
            .then(|| std::str::from_utf8(&self.payload).ok())
            .flatten()
    }

    pub fn stack_frames(&self) -> Option<Vec<u64>> {
        if self.kind != kind::STACK || !self.payload.len().is_multiple_of(8) {
            return None;
        }
        Some(
            self.payload
                .chunks_exact(8)
                .map(|bytes| u64::from_le_bytes(bytes.try_into().expect("stack frame")))
                .collect(),
        )
    }

    pub fn module_value(&self) -> Option<ModuleDictionaryValue> {
        (self.kind == kind::MODULE)
            .then(|| decode_module_payload(&self.payload))
            .flatten()
    }

    pub fn kind(&self) -> u16 {
        self.kind
    }

    pub fn id(&self) -> u64 {
        self.id
    }

    pub fn payload(&self) -> &[u8] {
        &self.payload
    }

    pub(crate) fn encoded_len(&self) -> usize {
        RECORD_HEADER_BYTES + self.payload.len()
    }

    fn new(kind: u16, id: u64, payload: Vec<u8>) -> Result<Self, DictionaryCodecError> {
        if id == 0 {
            return Err(DictionaryCodecError::ZeroId);
        }
        if payload.len() > MAX_DICTIONARY_PAYLOAD_BYTES {
            return Err(DictionaryCodecError::PayloadTooLarge {
                size: payload.len(),
                maximum: MAX_DICTIONARY_PAYLOAD_BYTES,
            });
        }
        validate_known_payload(kind, &payload)?;
        Ok(Self { kind, id, payload })
    }

    fn from_file(kind: u16, id: u64, payload: Vec<u8>) -> Result<Self, DictionaryCodecError> {
        if id == 0 {
            return Err(DictionaryCodecError::ZeroId);
        }
        if payload.len() > MAX_DICTIONARY_PAYLOAD_BYTES {
            return Err(DictionaryCodecError::PayloadTooLarge {
                size: payload.len(),
                maximum: MAX_DICTIONARY_PAYLOAD_BYTES,
            });
        }
        validate_known_payload(kind, &payload)?;
        Ok(Self { kind, id, payload })
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ModuleDictionaryValue {
    pub flags: u32,
    pub base_address: u64,
    pub image_size: u64,
    pub image_name_id: u64,
    pub pdb_name_id: u64,
    pub path_hash: [u8; 32],
    pub build_id: [u8; 32],
    pub pdb_guid: [u8; 16],
    pub pdb_age: u32,
}

pub mod module_flag {
    pub const PATH_HASH: u32 = 1 << 0;
    pub const BUILD_ID: u32 = 1 << 1;
    pub const PDB_ID: u32 = 1 << 2;
    pub const IMAGE_NAME: u32 = 1 << 3;
    pub const PDB_NAME: u32 = 1 << 4;
    pub const LEGACY_PAYLOAD: u32 = 1 << 31;
}

#[derive(Debug, PartialEq, Eq)]
pub struct DictionaryFileReadback {
    pub header: DictionaryFileHeader,
    pub records: Vec<DictionaryRecord>,
    pub truncated_tail: bool,
}

pub struct DictionaryFileWriter<W> {
    writer: W,
    bytes_written: u64,
    records_written: u64,
}

impl<W: Write> DictionaryFileWriter<W> {
    pub fn new(mut writer: W, header: DictionaryFileHeader) -> Result<Self, DictionaryCodecError> {
        writer.write_all(&encode_file_header(header))?;
        Ok(Self {
            writer,
            bytes_written: FILE_HEADER_BYTES as u64,
            records_written: 0,
        })
    }

    pub fn write_record(&mut self, record: &DictionaryRecord) -> Result<u64, DictionaryCodecError> {
        let payload_bytes = u32::try_from(record.payload.len()).map_err(|_| {
            DictionaryCodecError::PayloadTooLarge {
                size: record.payload.len(),
                maximum: MAX_DICTIONARY_PAYLOAD_BYTES,
            }
        })?;
        let header =
            encode_record_header(record.kind, record.id, payload_bytes, hash(&record.payload));
        self.writer.write_all(&header)?;
        self.writer.write_all(&record.payload)?;
        let written = RECORD_HEADER_BYTES as u64 + u64::from(payload_bytes);
        self.bytes_written = self.bytes_written.saturating_add(written);
        self.records_written = self.records_written.saturating_add(1);
        Ok(written)
    }

    pub fn flush(&mut self) -> Result<(), DictionaryCodecError> {
        self.writer.flush()?;
        Ok(())
    }

    pub fn get_ref(&self) -> &W {
        &self.writer
    }

    pub fn bytes_written(&self) -> u64 {
        self.bytes_written
    }

    pub fn records_written(&self) -> u64 {
        self.records_written
    }
}

pub fn read_dictionary_file<R: Read>(
    mut reader: R,
) -> Result<DictionaryFileReadback, DictionaryCodecError> {
    let mut file_header = [0u8; FILE_HEADER_BYTES];
    reader.read_exact(&mut file_header)?;
    let header = decode_file_header(&file_header)?;
    let mut records = Vec::new();
    let mut truncated_tail = false;

    loop {
        let mut record_header = [0u8; RECORD_HEADER_BYTES];
        match read_optional_exact(&mut reader, &mut record_header)? {
            OptionalRead::End => break,
            OptionalRead::Truncated => {
                truncated_tail = true;
                break;
            }
            OptionalRead::Complete => {}
        }
        let decoded = decode_record_header(&record_header)?;
        let payload_bytes = decoded.payload_bytes as usize;
        if payload_bytes > MAX_DICTIONARY_PAYLOAD_BYTES {
            return Err(DictionaryCodecError::PayloadTooLarge {
                size: payload_bytes,
                maximum: MAX_DICTIONARY_PAYLOAD_BYTES,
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
            return Err(DictionaryCodecError::ChecksumMismatch {
                id: decoded.id,
                expected: decoded.checksum,
                actual: actual_checksum,
            });
        }
        records.push(DictionaryRecord::from_file(
            decoded.kind,
            decoded.id,
            payload,
        )?);
    }

    Ok(DictionaryFileReadback {
        header,
        records,
        truncated_tail,
    })
}

#[derive(Debug, Error)]
pub enum DictionaryCodecError {
    #[error("YDDR dictionary I/O failed: {0}")]
    Io(#[from] io::Error),
    #[error("YDDR dictionary id must be non-zero")]
    ZeroId,
    #[error("YDDR dictionary payload is too large: size={size}, maximum={maximum}")]
    PayloadTooLarge { size: usize, maximum: usize },
    #[error("invalid YDDR dictionary file magic")]
    InvalidFileMagic,
    #[error("unsupported YDDR dictionary format: major={major}, minor={minor}")]
    UnsupportedFileFormat { major: u16, minor: u16 },
    #[error("invalid YDDR dictionary file header length: {0}")]
    InvalidFileHeaderLength(u16),
    #[error("YDDR dictionary file reserved field is not zero: {0}")]
    FileReservedFieldNotZero(u32),
    #[error("invalid YDDR dictionary record magic")]
    InvalidRecordMagic,
    #[error("unsupported YDDR dictionary record format: {0}")]
    UnsupportedRecordFormat(u16),
    #[error("YDDR dictionary record reserved field is not zero: {0}")]
    RecordReservedFieldNotZero(u32),
    #[error("invalid known YDDR dictionary payload: kind={kind}, bytes={bytes}")]
    InvalidKnownPayload { kind: u16, bytes: usize },
    #[error("YDDR dictionary checksum mismatch: id={id}, expected={expected}, actual={actual}")]
    ChecksumMismatch { id: u64, expected: u32, actual: u32 },
}

struct DecodedRecordHeader {
    kind: u16,
    id: u64,
    payload_bytes: u32,
    checksum: u32,
}

enum OptionalRead {
    End,
    Complete,
    Truncated,
}

fn validate_known_payload(kind: u16, payload: &[u8]) -> Result<(), DictionaryCodecError> {
    let valid = match kind {
        kind::PUBLIC_STRING => std::str::from_utf8(payload).is_ok(),
        kind::SENSITIVE_STRING_HASH => payload.len() == 32,
        kind::STACK => payload.len().is_multiple_of(8),
        kind::MODULE => decode_module_payload(payload).is_some(),
        _ => true,
    };
    if valid {
        Ok(())
    } else {
        Err(DictionaryCodecError::InvalidKnownPayload {
            kind,
            bytes: payload.len(),
        })
    }
}

fn decode_module_payload(payload: &[u8]) -> Option<ModuleDictionaryValue> {
    if payload.len() == LEGACY_MODULE_PAYLOAD_BYTES {
        return Some(ModuleDictionaryValue {
            flags: module_flag::PATH_HASH | module_flag::BUILD_ID | module_flag::LEGACY_PAYLOAD,
            base_address: read_u64(payload, 0),
            image_size: read_u64(payload, 8),
            image_name_id: 0,
            pdb_name_id: 0,
            path_hash: payload[16..48].try_into().ok()?,
            build_id: payload[48..80].try_into().ok()?,
            pdb_guid: [0; 16],
            pdb_age: 0,
        });
    }
    if payload.len() != MODULE_PAYLOAD_BYTES
        || read_u16(payload, 0) != MODULE_PAYLOAD_VERSION
        || read_u16(payload, 2) as usize != MODULE_PAYLOAD_BYTES
        || read_u32(payload, 124) != 0
    {
        return None;
    }
    Some(ModuleDictionaryValue {
        flags: read_u32(payload, 4),
        base_address: read_u64(payload, 8),
        image_size: read_u64(payload, 16),
        image_name_id: read_u64(payload, 24),
        pdb_name_id: read_u64(payload, 32),
        path_hash: payload[40..72].try_into().ok()?,
        build_id: payload[72..104].try_into().ok()?,
        pdb_guid: payload[104..120].try_into().ok()?,
        pdb_age: read_u32(payload, 120),
    })
}

fn encode_file_header(header: DictionaryFileHeader) -> [u8; FILE_HEADER_BYTES] {
    let mut bytes = [0u8; FILE_HEADER_BYTES];
    bytes[0..8].copy_from_slice(&FILE_MAGIC);
    bytes[8..10].copy_from_slice(&DICTIONARY_FILE_FORMAT_MAJOR.to_le_bytes());
    bytes[10..12].copy_from_slice(&DICTIONARY_FILE_FORMAT_MINOR.to_le_bytes());
    bytes[12..14].copy_from_slice(&(FILE_HEADER_BYTES as u16).to_le_bytes());
    bytes[14..16].copy_from_slice(&0u16.to_le_bytes());
    bytes[16..20].copy_from_slice(&0u32.to_le_bytes());
    bytes[20..28].copy_from_slice(&header.session_generation.to_le_bytes());
    bytes[28..36].copy_from_slice(&header.session_id.high().to_le_bytes());
    bytes[36..44].copy_from_slice(&header.session_id.low().to_le_bytes());
    bytes[44..48].copy_from_slice(&0u32.to_le_bytes());
    bytes
}

fn decode_file_header(
    bytes: &[u8; FILE_HEADER_BYTES],
) -> Result<DictionaryFileHeader, DictionaryCodecError> {
    if bytes[0..8] != FILE_MAGIC {
        return Err(DictionaryCodecError::InvalidFileMagic);
    }
    let major = read_u16(bytes, 8);
    let minor = read_u16(bytes, 10);
    if major != DICTIONARY_FILE_FORMAT_MAJOR || minor > DICTIONARY_FILE_FORMAT_MINOR {
        return Err(DictionaryCodecError::UnsupportedFileFormat { major, minor });
    }
    let header_bytes = read_u16(bytes, 12);
    if header_bytes as usize != FILE_HEADER_BYTES {
        return Err(DictionaryCodecError::InvalidFileHeaderLength(header_bytes));
    }
    let flags = read_u16(bytes, 14);
    let reserved = read_u32(bytes, 16) | read_u32(bytes, 44);
    if flags != 0 || reserved != 0 {
        return Err(DictionaryCodecError::FileReservedFieldNotZero(
            u32::from(flags) | reserved,
        ));
    }
    Ok(DictionaryFileHeader {
        session_generation: read_u64(bytes, 20),
        session_id: SessionId::new(read_u64(bytes, 28), read_u64(bytes, 36)),
    })
}

fn encode_record_header(
    kind: u16,
    id: u64,
    payload_bytes: u32,
    checksum: u32,
) -> [u8; RECORD_HEADER_BYTES] {
    let mut bytes = [0u8; RECORD_HEADER_BYTES];
    bytes[0..4].copy_from_slice(&RECORD_MAGIC);
    bytes[4..6].copy_from_slice(&RECORD_FORMAT_VERSION.to_le_bytes());
    bytes[6..8].copy_from_slice(&kind.to_le_bytes());
    bytes[8..12].copy_from_slice(&0u32.to_le_bytes());
    bytes[12..20].copy_from_slice(&id.to_le_bytes());
    bytes[20..24].copy_from_slice(&payload_bytes.to_le_bytes());
    bytes[24..28].copy_from_slice(&checksum.to_le_bytes());
    bytes[28..32].copy_from_slice(&0u32.to_le_bytes());
    bytes
}

fn decode_record_header(
    bytes: &[u8; RECORD_HEADER_BYTES],
) -> Result<DecodedRecordHeader, DictionaryCodecError> {
    if bytes[0..4] != RECORD_MAGIC {
        return Err(DictionaryCodecError::InvalidRecordMagic);
    }
    let version = read_u16(bytes, 4);
    if version != RECORD_FORMAT_VERSION {
        return Err(DictionaryCodecError::UnsupportedRecordFormat(version));
    }
    let reserved = read_u32(bytes, 8) | read_u32(bytes, 28);
    if reserved != 0 {
        return Err(DictionaryCodecError::RecordReservedFieldNotZero(reserved));
    }
    Ok(DecodedRecordHeader {
        kind: read_u16(bytes, 6),
        id: read_u64(bytes, 12),
        payload_bytes: read_u32(bytes, 20),
        checksum: read_u32(bytes, 24),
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

fn write_u16(bytes: &mut [u8], offset: usize, value: u16) {
    bytes[offset..offset + 2].copy_from_slice(&value.to_le_bytes());
}

fn write_u32(bytes: &mut [u8], offset: usize, value: u32) {
    bytes[offset..offset + 4].copy_from_slice(&value.to_le_bytes());
}

fn write_u64(bytes: &mut [u8], offset: usize, value: u64) {
    bytes[offset..offset + 8].copy_from_slice(&value.to_le_bytes());
}

#[cfg(test)]
mod tests {
    use std::io::Cursor;

    use super::DictionaryFileHeader;
    use super::DictionaryFileWriter;
    use super::DictionaryRecord;
    use super::ModuleDictionaryValue;
    use super::read_dictionary_file;
    use crate::SessionId;

    #[test]
    fn dictionary_round_trips_known_and_unknown_records() {
        let header = DictionaryFileHeader::new(SessionId::from_u128(17), 3);
        let mut writer =
            DictionaryFileWriter::new(Cursor::new(Vec::new()), header).expect("writer");
        let public = DictionaryRecord::public_string(1, "provider-name").expect("public string");
        let stack = DictionaryRecord::stack(2, &[0x1000, 0x2000]).expect("stack");
        let module = DictionaryRecord::module(
            3,
            ModuleDictionaryValue {
                flags: super::module_flag::PATH_HASH
                    | super::module_flag::BUILD_ID
                    | super::module_flag::PDB_ID
                    | super::module_flag::IMAGE_NAME
                    | super::module_flag::PDB_NAME,
                base_address: 0x0001_4000_0000,
                image_size: 4096,
                image_name_id: 6,
                pdb_name_id: 7,
                path_hash: [4; 32],
                build_id: [5; 32],
                pdb_guid: [8; 16],
                pdb_age: 9,
            },
        )
        .expect("module");
        let sensitive =
            DictionaryRecord::sensitive_string_hash(4, [6; 32]).expect("sensitive hash");
        let unknown = DictionaryRecord::new(999, 5, vec![7, 8, 9]).expect("unknown kind");
        writer.write_record(&public).expect("write public string");
        writer.write_record(&stack).expect("write stack");
        writer.write_record(&module).expect("write module");
        writer
            .write_record(&sensitive)
            .expect("write sensitive hash");
        writer.write_record(&unknown).expect("write unknown kind");
        let bytes = writer.writer.into_inner();

        let readback = read_dictionary_file(Cursor::new(bytes)).expect("read dictionary");
        assert_eq!(readback.header, header);
        assert_eq!(
            readback.records,
            vec![public, stack, module, sensitive, unknown]
        );
        assert!(!readback.truncated_tail);
    }

    #[test]
    fn dictionary_recovers_records_before_truncated_tail() {
        let header = DictionaryFileHeader::new(SessionId::from_u128(18), 4);
        let mut writer =
            DictionaryFileWriter::new(Cursor::new(Vec::new()), header).expect("writer");
        writer
            .write_record(&DictionaryRecord::public_string(1, "complete").expect("record"))
            .expect("first record");
        writer
            .write_record(&DictionaryRecord::stack(2, &[9, 10]).expect("record"))
            .expect("second record");
        let mut bytes = writer.writer.into_inner();
        bytes.truncate(bytes.len() - 3);

        let readback = read_dictionary_file(Cursor::new(bytes)).expect("recover dictionary");
        assert!(readback.truncated_tail);
        assert_eq!(readback.records.len(), 1);
        assert_eq!(readback.records[0].id(), 1);
    }

    #[test]
    fn module_dictionary_exposes_stable_identity_and_pdb_fields() {
        let expected = ModuleDictionaryValue {
            flags: super::module_flag::PATH_HASH | super::module_flag::PDB_ID,
            base_address: 0x140000000,
            image_size: 0x2000,
            image_name_id: 11,
            pdb_name_id: 12,
            path_hash: [13; 32],
            build_id: [14; 32],
            pdb_guid: [15; 16],
            pdb_age: 16,
        };
        let record = DictionaryRecord::module(17, expected).expect("module dictionary");
        assert_eq!(record.module_value(), Some(expected));
    }
}
