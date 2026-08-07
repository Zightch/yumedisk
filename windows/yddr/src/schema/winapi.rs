use thiserror::Error;

use super::EventRecord;
use super::provider;

pub const WINAPI_PAYLOAD_VERSION: u16 = 3;
const WINAPI_PAYLOAD_BYTES: usize = 112;
pub const WINAPI_COVERAGE_PAYLOAD_VERSION: u16 = 1;
const WINAPI_COVERAGE_PAYLOAD_BYTES: usize = 80;

pub mod winapi_event_kind {
    pub const API_RETURN: u16 = 1;
    pub const RUNTIME: u16 = 2;
    pub const MODULE_LOAD: u16 = 3;
    pub const COVERAGE: u16 = 4;
    pub const MODULE_UNLOAD: u16 = 5;
}

pub mod winapi_event_flag {
    pub const FAILED: u32 = 1 << 0;
    pub const PENDING: u32 = 1 << 1;
    pub const COMPLETION: u32 = 1 << 2;
    pub const STACK: u32 = 1 << 3;
    pub const INCIDENT_START: u32 = 1 << 4;
    pub const INCIDENT_ACTIVE: u32 = 1 << 5;
    pub const NATIVE_STATUS: u32 = 1 << 6;
    pub const NONBLOCKING: u32 = 1 << 7;
    pub const DYNAMIC_RESOLUTION: u32 = 1 << 8;
    pub const HOOK_SUBSTITUTED: u32 = 1 << 9;
    pub const MULTI_COMPLETION: u32 = 1 << 10;
    pub const AGGREGATE: u32 = 1 << 11;
    pub const SAMPLED: u32 = 1 << 12;
    pub const EXPECTED: u32 = 1 << 13;
    pub const DEVICE_COMMAND: u32 = 1 << 14;
}

pub mod winapi_aggregate_outcome {
    pub const SUCCESS: u32 = 0;
    pub const TIMEOUT: u32 = 1;
    pub const ABANDONED: u32 = 2;
    pub const ALERTED: u32 = 3;
    pub const WOULD_BLOCK: u32 = 4;
    pub const PENDING: u32 = 5;
    pub const EXPECTED: u32 = 6;
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct WinApiDomain(u16);

impl WinApiDomain {
    pub const UNKNOWN: Self = Self(0);
    pub const NETWORK: Self = Self(1);
    pub const FILE_DEVICE: Self = Self(2);
    pub const WAIT_SYNC: Self = Self(3);
    pub const THREAD_PROCESS: Self = Self(4);
    pub const MODULE_EXCEPTION: Self = Self(5);
    pub const MEMORY_TIME: Self = Self(6);
    pub const ERROR: Self = Self(7);
    pub const OTHER: Self = Self(8);

    pub const fn from_raw(value: u16) -> Self {
        Self(value)
    }

    pub const fn raw(self) -> u16 {
        self.0
    }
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
    pub const CREATE_IO_COMPLETION_PORT: Self = Self(30);
    pub const POST_QUEUED_COMPLETION_STATUS: Self = Self(31);
    pub const SELECT: Self = Self(32);
    pub const IOCTLSOCKET: Self = Self(33);
    pub const WAIT_FOR_SINGLE_OBJECT_EX: Self = Self(34);
    pub const WAIT_FOR_MULTIPLE_OBJECTS: Self = Self(35);
    pub const WAIT_FOR_MULTIPLE_OBJECTS_EX: Self = Self(36);
    pub const SLEEP: Self = Self(37);
    pub const SLEEP_EX: Self = Self(38);
    pub const SET_EVENT: Self = Self(39);
    pub const RESET_EVENT: Self = Self(40);
    pub const CREATE_THREAD: Self = Self(41);
    pub const TERMINATE_PROCESS: Self = Self(42);
    pub const EXIT_PROCESS: Self = Self(43);
    pub const LOAD_LIBRARY_EX_W: Self = Self(44);
    pub const FREE_LIBRARY: Self = Self(45);
    pub const GET_PROC_ADDRESS: Self = Self(46);
    pub const LDR_GET_PROCEDURE_ADDRESS: Self = Self(47);
    pub const ADD_VECTORED_EXCEPTION_HANDLER: Self = Self(48);
    pub const SET_UNHANDLED_EXCEPTION_FILTER: Self = Self(49);
    pub const VIRTUAL_ALLOC: Self = Self(50);
    pub const VIRTUAL_FREE: Self = Self(51);
    pub const VIRTUAL_PROTECT: Self = Self(52);
    pub const CREATE_FILE_MAPPING_W: Self = Self(53);
    pub const MAP_VIEW_OF_FILE: Self = Self(54);
    pub const UNMAP_VIEW_OF_FILE: Self = Self(55);
    pub const NT_CANCEL_IO_FILE_EX: Self = Self(56);
    pub const CANCEL_IO: Self = Self(57);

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
    pub domain: WinApiDomain,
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
    pub device_command: u32,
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
                | winapi_event_kind::MODULE_UNLOAD
        )
    {
        return Ok(None);
    }
    validate_payload(&event.payload)?;
    Ok(Some(WinApiEvent {
        api: WinApiId::from_raw(read_u16(&event.payload, 4)),
        related_api: WinApiId::from_raw(read_u16(&event.payload, 6)),
        domain: WinApiDomain::from_raw(read_u16(&event.payload, 36)),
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
        device_command: read_u32(&event.payload, 104),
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
    put_u16(&mut payload, 36, event.domain.raw());
    put_u64(&mut payload, 40, event.native_sequence);
    put_u64(&mut payload, 48, event.correlation_id);
    put_u64(&mut payload, 56, event.qpc_begin);
    put_u64(&mut payload, 64, event.qpc_end);
    put_u64(&mut payload, 72, event.submitted_qpc);
    put_u64(&mut payload, 80, event.object);
    put_u64(&mut payload, 88, event.overlapped);
    put_u64(&mut payload, 96, event.auxiliary);
    put_u32(&mut payload, 104, event.device_command);
    payload
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct WinApiCoverage {
    pub source: u16,
    pub classification: u16,
    pub domain: WinApiDomain,
    pub reason: u16,
    pub api: WinApiId,
    pub flags: u16,
    pub qpc: u64,
    pub product_module_base: u64,
    pub resolved_address: u64,
    pub replacement_address: u64,
    pub product_module_name_id: u64,
    pub imported_module_name_id: u64,
    pub function_name_id: u64,
}

pub fn decode_winapi_coverage(
    event: &EventRecord,
) -> Result<Option<WinApiCoverage>, WinApiCoverageCodecError> {
    if event.header.provider_id != provider::WINAPI
        || event.header.event_kind != winapi_event_kind::COVERAGE
    {
        return Ok(None);
    }
    validate_coverage_payload(&event.payload)?;
    Ok(Some(WinApiCoverage {
        source: read_u16(&event.payload, 4),
        classification: read_u16(&event.payload, 6),
        domain: WinApiDomain::from_raw(read_u16(&event.payload, 8)),
        reason: read_u16(&event.payload, 10),
        api: WinApiId::from_raw(read_u16(&event.payload, 12)),
        flags: read_u16(&event.payload, 14),
        qpc: read_u64(&event.payload, 16),
        product_module_base: read_u64(&event.payload, 24),
        resolved_address: read_u64(&event.payload, 32),
        replacement_address: read_u64(&event.payload, 40),
        product_module_name_id: read_u64(&event.payload, 48),
        imported_module_name_id: read_u64(&event.payload, 56),
        function_name_id: read_u64(&event.payload, 64),
    }))
}

pub(crate) fn encode_winapi_coverage(coverage: WinApiCoverage) -> Vec<u8> {
    let mut payload = vec![0; WINAPI_COVERAGE_PAYLOAD_BYTES];
    put_u16(&mut payload, 0, WINAPI_COVERAGE_PAYLOAD_VERSION);
    put_u16(&mut payload, 2, WINAPI_COVERAGE_PAYLOAD_BYTES as u16);
    put_u16(&mut payload, 4, coverage.source);
    put_u16(&mut payload, 6, coverage.classification);
    put_u16(&mut payload, 8, coverage.domain.raw());
    put_u16(&mut payload, 10, coverage.reason);
    put_u16(&mut payload, 12, coverage.api.raw());
    put_u16(&mut payload, 14, coverage.flags);
    put_u64(&mut payload, 16, coverage.qpc);
    put_u64(&mut payload, 24, coverage.product_module_base);
    put_u64(&mut payload, 32, coverage.resolved_address);
    put_u64(&mut payload, 40, coverage.replacement_address);
    put_u64(&mut payload, 48, coverage.product_module_name_id);
    put_u64(&mut payload, 56, coverage.imported_module_name_id);
    put_u64(&mut payload, 64, coverage.function_name_id);
    payload
}

#[derive(Debug, Error, PartialEq, Eq)]
pub enum WinApiCoverageCodecError {
    #[error(
        "YDDR WinAPI coverage payload is truncated: available={available}, required={required}"
    )]
    Truncated { available: usize, required: usize },
    #[error("unsupported YDDR WinAPI coverage payload version: {0}")]
    UnsupportedVersion(u16),
    #[error(
        "invalid YDDR WinAPI coverage payload struct size: declared={declared}, minimum={minimum}, available={available}"
    )]
    InvalidStructSize {
        declared: usize,
        minimum: usize,
        available: usize,
    },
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

fn validate_coverage_payload(payload: &[u8]) -> Result<(), WinApiCoverageCodecError> {
    if payload.len() < 4 {
        return Err(WinApiCoverageCodecError::Truncated {
            available: payload.len(),
            required: 4,
        });
    }
    let version = read_u16(payload, 0);
    if version != WINAPI_COVERAGE_PAYLOAD_VERSION {
        return Err(WinApiCoverageCodecError::UnsupportedVersion(version));
    }
    let declared = read_u16(payload, 2) as usize;
    if declared < WINAPI_COVERAGE_PAYLOAD_BYTES || declared > payload.len() {
        return Err(WinApiCoverageCodecError::InvalidStructSize {
            declared,
            minimum: WINAPI_COVERAGE_PAYLOAD_BYTES,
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
    use super::WinApiCoverage;
    use super::WinApiDomain;
    use super::WinApiEvent;
    use super::WinApiId;
    use super::decode_winapi_coverage;
    use super::decode_winapi_event;
    use super::encode_winapi_coverage;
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
            domain: WinApiDomain::NETWORK,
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
            device_command: 21,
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

    #[test]
    fn winapi_coverage_payload_round_trips_names_and_classification_ids() {
        let expected = WinApiCoverage {
            source: 2,
            classification: 1,
            domain: WinApiDomain::NETWORK,
            reason: 2,
            api: WinApiId::RECV,
            flags: 3,
            qpc: 4,
            product_module_base: 5,
            resolved_address: 6,
            replacement_address: 7,
            product_module_name_id: 8,
            imported_module_name_id: 9,
            function_name_id: 10,
        };
        let event = EventRecord::new(
            EventHeader::new(provider::WINAPI, winapi_event_kind::COVERAGE),
            encode_winapi_coverage(expected),
        )
        .expect("WinAPI coverage event");
        assert_eq!(
            decode_winapi_coverage(&event).expect("decode WinAPI coverage"),
            Some(expected)
        );
        assert_eq!(
            super::decode_winapi_event(&event).expect("skip coverage as API event"),
            None
        );
    }
}
