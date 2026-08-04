use thiserror::Error;

use super::EVENT_SCHEMA_MAJOR;
use super::EVENT_SCHEMA_MINOR;

pub const EVENT_HEADER_BYTES: usize = 136;
pub const MAX_EVENT_PAYLOAD_BYTES: usize = 64 * 1024;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct EventHeader {
    pub schema_major: u16,
    pub schema_minor: u16,
    pub provider_id: u16,
    pub event_kind: u16,
    pub flags: u32,
    pub sequence: u64,
    pub session_generation: u64,
    pub monotonic_ticks: u64,
    pub duration_ticks: u64,
    pub process_id: u32,
    pub thread_id: u32,
    pub incident_id: u64,
    pub operation_id: u64,
    pub request_id: u64,
    pub frame_id: u64,
    pub product_session_id: u64,
    pub span_id: u64,
    pub snapshot_id: u64,
    pub stack_id: u64,
    pub result_code: i64,
}

impl EventHeader {
    pub fn new(provider_id: u16, event_kind: u16) -> Self {
        Self {
            schema_major: EVENT_SCHEMA_MAJOR,
            schema_minor: EVENT_SCHEMA_MINOR,
            provider_id,
            event_kind,
            flags: 0,
            sequence: 0,
            session_generation: 0,
            monotonic_ticks: 0,
            duration_ticks: 0,
            process_id: std::process::id(),
            thread_id: 0,
            incident_id: 0,
            operation_id: 0,
            request_id: 0,
            frame_id: 0,
            product_session_id: 0,
            span_id: 0,
            snapshot_id: 0,
            stack_id: 0,
            result_code: 0,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct EventRecord {
    pub header: EventHeader,
    pub payload: Vec<u8>,
}

impl EventRecord {
    pub fn new(header: EventHeader, payload: Vec<u8>) -> Result<Self, EventCodecError> {
        if payload.len() > MAX_EVENT_PAYLOAD_BYTES {
            return Err(EventCodecError::PayloadTooLarge {
                size: payload.len(),
                maximum: MAX_EVENT_PAYLOAD_BYTES,
            });
        }
        Ok(Self { header, payload })
    }

    pub(crate) fn encoded_len(&self) -> usize {
        EVENT_HEADER_BYTES + self.payload.len()
    }

    pub(crate) fn encode_into(&self, output: &mut Vec<u8>) -> Result<(), EventCodecError> {
        if self.header.schema_major != EVENT_SCHEMA_MAJOR {
            return Err(EventCodecError::UnsupportedSchemaMajor {
                found: self.header.schema_major,
                supported: EVENT_SCHEMA_MAJOR,
            });
        }
        if self.header.schema_minor > EVENT_SCHEMA_MINOR {
            return Err(EventCodecError::UnsupportedSchemaMinor {
                found: self.header.schema_minor,
                supported: EVENT_SCHEMA_MINOR,
            });
        }
        if self.payload.len() > MAX_EVENT_PAYLOAD_BYTES {
            return Err(EventCodecError::PayloadTooLarge {
                size: self.payload.len(),
                maximum: MAX_EVENT_PAYLOAD_BYTES,
            });
        }
        let total_bytes =
            u32::try_from(self.encoded_len()).expect("bounded YDDR event length should fit in u32");
        let payload_bytes = u32::try_from(self.payload.len())
            .expect("bounded YDDR payload length should fit in u32");

        let header_start = output.len();
        put_u32(output, total_bytes);
        put_u16(output, self.header.schema_major);
        put_u16(output, self.header.schema_minor);
        put_u16(output, self.header.provider_id);
        put_u16(output, self.header.event_kind);
        put_u32(output, self.header.flags);
        put_u64(output, self.header.sequence);
        put_u64(output, self.header.session_generation);
        put_u64(output, self.header.monotonic_ticks);
        put_u64(output, self.header.duration_ticks);
        put_u32(output, self.header.process_id);
        put_u32(output, self.header.thread_id);
        put_u64(output, self.header.incident_id);
        put_u64(output, self.header.operation_id);
        put_u64(output, self.header.request_id);
        put_u64(output, self.header.frame_id);
        put_u64(output, self.header.product_session_id);
        put_u64(output, self.header.span_id);
        put_u64(output, self.header.snapshot_id);
        put_u64(output, self.header.stack_id);
        put_i64(output, self.header.result_code);
        put_u32(output, payload_bytes);
        put_u32(output, 0);
        debug_assert_eq!(output.len() - header_start, EVENT_HEADER_BYTES);
        output.extend_from_slice(&self.payload);
        Ok(())
    }

    pub(crate) fn decode(bytes: &[u8]) -> Result<(Self, usize), EventCodecError> {
        if bytes.len() < EVENT_HEADER_BYTES {
            return Err(EventCodecError::TruncatedHeader {
                available: bytes.len(),
                required: EVENT_HEADER_BYTES,
            });
        }
        let mut cursor = ByteCursor::new(bytes);
        let total_bytes = cursor.u32()? as usize;
        let schema_major = cursor.u16()?;
        let schema_minor = cursor.u16()?;
        if schema_major != EVENT_SCHEMA_MAJOR {
            return Err(EventCodecError::UnsupportedSchemaMajor {
                found: schema_major,
                supported: EVENT_SCHEMA_MAJOR,
            });
        }
        if schema_minor > EVENT_SCHEMA_MINOR {
            return Err(EventCodecError::UnsupportedSchemaMinor {
                found: schema_minor,
                supported: EVENT_SCHEMA_MINOR,
            });
        }
        let provider_id = cursor.u16()?;
        let event_kind = cursor.u16()?;
        let flags = cursor.u32()?;
        let sequence = cursor.u64()?;
        let session_generation = cursor.u64()?;
        let monotonic_ticks = cursor.u64()?;
        let duration_ticks = cursor.u64()?;
        let process_id = cursor.u32()?;
        let thread_id = cursor.u32()?;
        let incident_id = cursor.u64()?;
        let operation_id = cursor.u64()?;
        let request_id = cursor.u64()?;
        let frame_id = cursor.u64()?;
        let product_session_id = cursor.u64()?;
        let span_id = cursor.u64()?;
        let snapshot_id = cursor.u64()?;
        let stack_id = cursor.u64()?;
        let result_code = cursor.i64()?;
        let payload_bytes = cursor.u32()? as usize;
        let reserved = cursor.u32()?;

        if reserved != 0 {
            return Err(EventCodecError::ReservedFieldNotZero { value: reserved });
        }
        if payload_bytes > MAX_EVENT_PAYLOAD_BYTES {
            return Err(EventCodecError::PayloadTooLarge {
                size: payload_bytes,
                maximum: MAX_EVENT_PAYLOAD_BYTES,
            });
        }
        let expected_total = EVENT_HEADER_BYTES + payload_bytes;
        if total_bytes != expected_total {
            return Err(EventCodecError::InvalidEventLength {
                declared: total_bytes,
                expected: expected_total,
            });
        }
        if bytes.len() < total_bytes {
            return Err(EventCodecError::TruncatedPayload {
                available: bytes.len().saturating_sub(EVENT_HEADER_BYTES),
                required: payload_bytes,
            });
        }

        Ok((
            Self {
                header: EventHeader {
                    schema_major,
                    schema_minor,
                    provider_id,
                    event_kind,
                    flags,
                    sequence,
                    session_generation,
                    monotonic_ticks,
                    duration_ticks,
                    process_id,
                    thread_id,
                    incident_id,
                    operation_id,
                    request_id,
                    frame_id,
                    product_session_id,
                    span_id,
                    snapshot_id,
                    stack_id,
                    result_code,
                },
                payload: bytes[EVENT_HEADER_BYTES..total_bytes].to_vec(),
            },
            total_bytes,
        ))
    }
}

#[derive(Debug, Error, PartialEq, Eq)]
pub enum EventCodecError {
    #[error("YDDR event payload is too large: size={size}, maximum={maximum}")]
    PayloadTooLarge { size: usize, maximum: usize },
    #[error("unsupported YDDR event schema major: found={found}, supported={supported}")]
    UnsupportedSchemaMajor { found: u16, supported: u16 },
    #[error("unsupported YDDR event schema minor: found={found}, supported={supported}")]
    UnsupportedSchemaMinor { found: u16, supported: u16 },
    #[error("truncated YDDR event header: available={available}, required={required}")]
    TruncatedHeader { available: usize, required: usize },
    #[error("truncated YDDR event payload: available={available}, required={required}")]
    TruncatedPayload { available: usize, required: usize },
    #[error("invalid YDDR event length: declared={declared}, expected={expected}")]
    InvalidEventLength { declared: usize, expected: usize },
    #[error("YDDR event reserved field is not zero: value={value}")]
    ReservedFieldNotZero { value: u32 },
}

struct ByteCursor<'a> {
    bytes: &'a [u8],
    offset: usize,
}

impl<'a> ByteCursor<'a> {
    fn new(bytes: &'a [u8]) -> Self {
        Self { bytes, offset: 0 }
    }

    fn take<const N: usize>(&mut self) -> Result<[u8; N], EventCodecError> {
        let end = self.offset + N;
        let Some(slice) = self.bytes.get(self.offset..end) else {
            return Err(EventCodecError::TruncatedHeader {
                available: self.bytes.len(),
                required: EVENT_HEADER_BYTES,
            });
        };
        self.offset = end;
        Ok(slice.try_into().expect("fixed byte slice length"))
    }

    fn u16(&mut self) -> Result<u16, EventCodecError> {
        Ok(u16::from_le_bytes(self.take()?))
    }

    fn u32(&mut self) -> Result<u32, EventCodecError> {
        Ok(u32::from_le_bytes(self.take()?))
    }

    fn u64(&mut self) -> Result<u64, EventCodecError> {
        Ok(u64::from_le_bytes(self.take()?))
    }

    fn i64(&mut self) -> Result<i64, EventCodecError> {
        Ok(i64::from_le_bytes(self.take()?))
    }
}

fn put_u16(output: &mut Vec<u8>, value: u16) {
    output.extend_from_slice(&value.to_le_bytes());
}

fn put_u32(output: &mut Vec<u8>, value: u32) {
    output.extend_from_slice(&value.to_le_bytes());
}

fn put_u64(output: &mut Vec<u8>, value: u64) {
    output.extend_from_slice(&value.to_le_bytes());
}

fn put_i64(output: &mut Vec<u8>, value: i64) {
    output.extend_from_slice(&value.to_le_bytes());
}

#[cfg(test)]
mod tests {
    use super::EVENT_HEADER_BYTES;
    use super::EventHeader;
    use super::EventRecord;
    use crate::schema::provider;

    #[test]
    fn event_record_round_trips_all_envelope_fields() {
        let mut header = EventHeader::new(provider::PRODUCT, 0x1234);
        header.flags = 5;
        header.sequence = 10;
        header.session_generation = 11;
        header.monotonic_ticks = 12;
        header.duration_ticks = 13;
        header.process_id = 14;
        header.thread_id = 15;
        header.incident_id = 16;
        header.operation_id = 17;
        header.request_id = 18;
        header.frame_id = 19;
        header.product_session_id = 20;
        header.span_id = 21;
        header.snapshot_id = 22;
        header.stack_id = 23;
        header.result_code = -24;
        let event = EventRecord::new(header, b"probe-payload".to_vec()).expect("build event");

        let mut encoded = Vec::new();
        event.encode_into(&mut encoded).expect("encode event");
        assert_eq!(encoded.len(), EVENT_HEADER_BYTES + b"probe-payload".len());

        let (decoded, consumed) = EventRecord::decode(&encoded).expect("decode event");
        assert_eq!(consumed, encoded.len());
        assert_eq!(decoded, event);
    }

    #[test]
    fn unknown_provider_and_event_kind_remain_decodable() {
        let event = EventRecord::new(EventHeader::new(u16::MAX, u16::MAX), Vec::new())
            .expect("build unknown event");
        let mut encoded = Vec::new();
        event.encode_into(&mut encoded).expect("encode event");
        let (decoded, _) = EventRecord::decode(&encoded).expect("decode unknown event");
        assert_eq!(decoded.header.provider_id, u16::MAX);
        assert_eq!(decoded.header.event_kind, u16::MAX);
    }

    #[test]
    fn future_schema_minor_is_rejected() {
        let mut header = EventHeader::new(provider::CORE, 1);
        header.schema_minor += 1;
        let event = EventRecord::new(header, Vec::new()).expect("build future event");
        let error = event
            .encode_into(&mut Vec::new())
            .expect_err("future event schema should fail");
        assert!(matches!(
            error,
            super::EventCodecError::UnsupportedSchemaMinor { .. }
        ));
    }
}
