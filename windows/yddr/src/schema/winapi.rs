use thiserror::Error;

use super::EventRecord;
use super::provider;

pub const WINAPI_PAYLOAD_VERSION: u16 = 1;
const WINAPI_PAYLOAD_BYTES: usize = 104;

pub mod winapi_event_kind {
    pub const API_RETURN: u16 = 1;
    pub const RUNTIME: u16 = 2;
    pub const MODULE_LOAD: u16 = 3;
}

pub mod winapi_event_flag {
    pub const FAILED: u32 = 1 << 0;
    pub const PENDING: u32 = 1 << 1;
    pub const COMPLETION: u32 = 1 << 2;
    pub const STACK: u32 = 1 << 3;
    pub const INCIDENT_START: u32 = 1 << 4;
    pub const INCIDENT_ACTIVE: u32 = 1 << 5;
    pub const NATIVE_STATUS: u32 = 1 << 6;
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct WinApiId(u16);

impl WinApiId {
    pub const NONE: Self = Self(0);
    pub const RECV: Self = Self(1);
    pub const SEND: Self = Self(2);
    pub const WSA_RECV: Self = Self(3);
    pub const WSA_SEND: Self = Self(4);
    pub const WSA_GET_OVERLAPPED_RESULT: Self = Self(5);
    pub const GET_OVERLAPPED_RESULT: Self = Self(6);
    pub const GET_QUEUED_COMPLETION_STATUS: Self = Self(7);
    pub const GET_QUEUED_COMPLETION_STATUS_EX: Self = Self(8);
    pub const CONNECT: Self = Self(9);
    pub const SHUTDOWN: Self = Self(10);
    pub const CLOSE_SOCKET: Self = Self(11);
    pub const WSA_IOCTL: Self = Self(12);
    pub const WSA_GET_LAST_ERROR: Self = Self(13);
    pub const READ_FILE: Self = Self(14);
    pub const WRITE_FILE: Self = Self(15);
    pub const READ_FILE_EX: Self = Self(16);
    pub const WRITE_FILE_EX: Self = Self(17);
    pub const DEVICE_IO_CONTROL: Self = Self(18);
    pub const CANCEL_IO_EX: Self = Self(19);
    pub const CREATE_FILE_W: Self = Self(20);
    pub const CLOSE_HANDLE: Self = Self(21);
    pub const GET_LAST_ERROR: Self = Self(22);
    pub const NT_READ_FILE: Self = Self(23);
    pub const NT_WRITE_FILE: Self = Self(24);
    pub const NT_DEVICE_IO_CONTROL_FILE: Self = Self(25);
    pub const RTL_NT_STATUS_TO_DOS_ERROR: Self = Self(26);
    pub const WAIT_FOR_SINGLE_OBJECT: Self = Self(27);
    pub const NT_CREATE_FILE: Self = Self(28);
    pub const NT_OPEN_FILE: Self = Self(29);

    pub const fn from_raw(value: u16) -> Self {
        Self(value)
    }

    pub const fn raw(self) -> u16 {
        self.0
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct WinApiEvent {
    pub api: WinApiId,
    pub related_api: WinApiId,
    pub flags: u32,
    pub native_sequence: u64,
    pub correlation_id: u64,
    pub qpc_begin: u64,
    pub qpc_end: u64,
    pub submitted_qpc: u64,
    pub object: u64,
    pub overlapped: u64,
    pub auxiliary: u64,
    pub raw_error: i32,
    pub last_error: u32,
    pub wsa_error: i32,
    pub requested_bytes: u32,
    pub completed_bytes: u32,
    pub control_code: u32,
}

pub fn decode_winapi_event(
    event: &EventRecord,
) -> Result<Option<WinApiEvent>, WinApiEventCodecError> {
    if event.header.provider_id != provider::WINAPI
        || !matches!(
            event.header.event_kind,
            winapi_event_kind::API_RETURN
                | winapi_event_kind::RUNTIME
                | winapi_event_kind::MODULE_LOAD
        )
    {
        return Ok(None);
    }
    validate_payload(&event.payload)?;
    Ok(Some(WinApiEvent {
        api: WinApiId::from_raw(read_u16(&event.payload, 4)),
        related_api: WinApiId::from_raw(read_u16(&event.payload, 6)),
        flags: read_u32(&event.payload, 8),
        raw_error: read_i32(&event.payload, 12),
        last_error: read_u32(&event.payload, 16),
        wsa_error: read_i32(&event.payload, 20),
        requested_bytes: read_u32(&event.payload, 24),
        completed_bytes: read_u32(&event.payload, 28),
        control_code: read_u32(&event.payload, 32),
        native_sequence: read_u64(&event.payload, 40),
        correlation_id: read_u64(&event.payload, 48),
        qpc_begin: read_u64(&event.payload, 56),
        qpc_end: read_u64(&event.payload, 64),
        submitted_qpc: read_u64(&event.payload, 72),
        object: read_u64(&event.payload, 80),
        overlapped: read_u64(&event.payload, 88),
        auxiliary: read_u64(&event.payload, 96),
    }))
}

pub(crate) fn encode_winapi_event(event: WinApiEvent) -> Vec<u8> {
    let mut payload = vec![0; WINAPI_PAYLOAD_BYTES];
    put_u16(&mut payload, 0, WINAPI_PAYLOAD_VERSION);
    put_u16(&mut payload, 2, WINAPI_PAYLOAD_BYTES as u16);
    put_u16(&mut payload, 4, event.api.raw());
    put_u16(&mut payload, 6, event.related_api.raw());
    put_u32(&mut payload, 8, event.flags);
    put_i32(&mut payload, 12, event.raw_error);
    put_u32(&mut payload, 16, event.last_error);
    put_i32(&mut payload, 20, event.wsa_error);
    put_u32(&mut payload, 24, event.requested_bytes);
    put_u32(&mut payload, 28, event.completed_bytes);
    put_u32(&mut payload, 32, event.control_code);
    put_u64(&mut payload, 40, event.native_sequence);
    put_u64(&mut payload, 48, event.correlation_id);
    put_u64(&mut payload, 56, event.qpc_begin);
    put_u64(&mut payload, 64, event.qpc_end);
    put_u64(&mut payload, 72, event.submitted_qpc);
    put_u64(&mut payload, 80, event.object);
    put_u64(&mut payload, 88, event.overlapped);
    put_u64(&mut payload, 96, event.auxiliary);
    payload
}

#[derive(Debug, Error, PartialEq, Eq)]
pub enum WinApiEventCodecError {
    #[error("YDDR WinAPI payload is truncated: available={available}, required={required}")]
    Truncated { available: usize, required: usize },
    #[error("unsupported YDDR WinAPI payload version: {0}")]
    UnsupportedVersion(u16),
    #[error(
        "invalid YDDR WinAPI payload struct size: declared={declared}, minimum={minimum}, available={available}"
    )]
    InvalidStructSize {
        declared: usize,
        minimum: usize,
        available: usize,
    },
}

fn validate_payload(payload: &[u8]) -> Result<(), WinApiEventCodecError> {
    if payload.len() < 4 {
        return Err(WinApiEventCodecError::Truncated {
            available: payload.len(),
            required: 4,
        });
    }
    let version = read_u16(payload, 0);
    if version != WINAPI_PAYLOAD_VERSION {
        return Err(WinApiEventCodecError::UnsupportedVersion(version));
    }
    let declared = read_u16(payload, 2) as usize;
    if declared < WINAPI_PAYLOAD_BYTES || declared > payload.len() {
        return Err(WinApiEventCodecError::InvalidStructSize {
            declared,
            minimum: WINAPI_PAYLOAD_BYTES,
            available: payload.len(),
        });
    }
    Ok(())
}

fn put_u16(payload: &mut [u8], offset: usize, value: u16) {
    payload[offset..offset + 2].copy_from_slice(&value.to_le_bytes());
}

fn put_u32(payload: &mut [u8], offset: usize, value: u32) {
    payload[offset..offset + 4].copy_from_slice(&value.to_le_bytes());
}

fn put_i32(payload: &mut [u8], offset: usize, value: i32) {
    payload[offset..offset + 4].copy_from_slice(&value.to_le_bytes());
}

fn put_u64(payload: &mut [u8], offset: usize, value: u64) {
    payload[offset..offset + 8].copy_from_slice(&value.to_le_bytes());
}

fn read_u16(payload: &[u8], offset: usize) -> u16 {
    u16::from_le_bytes(payload[offset..offset + 2].try_into().expect("u16 field"))
}

fn read_u32(payload: &[u8], offset: usize) -> u32 {
    u32::from_le_bytes(payload[offset..offset + 4].try_into().expect("u32 field"))
}

fn read_i32(payload: &[u8], offset: usize) -> i32 {
    i32::from_le_bytes(payload[offset..offset + 4].try_into().expect("i32 field"))
}

fn read_u64(payload: &[u8], offset: usize) -> u64 {
    u64::from_le_bytes(payload[offset..offset + 8].try_into().expect("u64 field"))
}

#[cfg(test)]
mod tests {
    use super::WinApiEvent;
    use super::WinApiId;
    use super::decode_winapi_event;
    use super::encode_winapi_event;
    use super::winapi_event_kind;
    use crate::EventHeader;
    use crate::EventRecord;
    use crate::schema::provider;

    #[test]
    fn winapi_payload_round_trips_fixed_fields() {
        let expected = WinApiEvent {
            api: WinApiId::WSA_RECV,
            related_api: WinApiId::WSA_GET_OVERLAPPED_RESULT,
            flags: 7,
            native_sequence: 8,
            correlation_id: 9,
            qpc_begin: 10,
            qpc_end: 11,
            submitted_qpc: 12,
            object: 13,
            overlapped: 14,
            auxiliary: 15,
            raw_error: 997,
            last_error: 16,
            wsa_error: 17,
            requested_bytes: 18,
            completed_bytes: 19,
            control_code: 20,
        };
        let event = EventRecord::new(
            EventHeader::new(provider::WINAPI, winapi_event_kind::API_RETURN),
            encode_winapi_event(expected),
        )
        .expect("WinAPI event");
        assert_eq!(
            decode_winapi_event(&event).expect("decode WinAPI event"),
            Some(expected)
        );
    }

    #[test]
    fn unknown_winapi_event_kind_remains_skippable() {
        let event = EventRecord::new(EventHeader::new(provider::WINAPI, u16::MAX), Vec::new())
            .expect("unknown WinAPI event");
        assert_eq!(decode_winapi_event(&event).expect("skip unknown"), None);
    }
}
