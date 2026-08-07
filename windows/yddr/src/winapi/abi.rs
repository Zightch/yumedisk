use std::ffi::c_char;
use std::ffi::c_void;
use std::mem::size_of;

use crate::AbiVersion;
use crate::SessionId;

pub(crate) const RESULT_OK: u32 = 0;
pub(crate) const RESULT_INVALID_ARGUMENT: u32 = 1;
pub(crate) const RESULT_ABI_MISMATCH: u32 = 2;
pub(crate) const RESULT_INVALID_STATE: u32 = 3;
pub(crate) const RESULT_SYSTEM_ERROR: u32 = 4;
pub(crate) const RESULT_TIMEOUT: u32 = 5;
pub(crate) const RESULT_NO_HOOKS: u32 = 6;

pub(crate) const fn result_name(result: u32) -> &'static str {
    match result {
        RESULT_OK => "ok",
        RESULT_INVALID_ARGUMENT => "invalid_argument",
        RESULT_ABI_MISMATCH => "abi_mismatch",
        RESULT_INVALID_STATE => "invalid_state",
        RESULT_SYSTEM_ERROR => "system_error",
        RESULT_TIMEOUT => "timeout",
        RESULT_NO_HOOKS => "no_hooks",
        _ => "unknown",
    }
}

pub(crate) const STATE_UNINITIALIZED: u32 = 0;
pub(crate) const STATE_INITIALIZED: u32 = 1;
pub(crate) const STATE_RUNNING: u32 = 2;
pub(crate) const STATE_STOPPING: u32 = 3;
pub(crate) const STATE_SHUTDOWN: u32 = 4;
pub(crate) const STATE_FAILED: u32 = 5;

pub(crate) const EVENT_SCHEMA_MAJOR: u16 = 1;
pub(crate) const EVENT_SCHEMA_MINOR: u16 = 2;
pub(crate) const EVENT_STACK_CAPACITY: usize = 32;
pub(crate) const COVERAGE_PRODUCT_MODULE_BYTES: usize = 64;
pub(crate) const COVERAGE_IMPORTED_MODULE_BYTES: usize = 64;
pub(crate) const COVERAGE_FUNCTION_BYTES: usize = 128;

pub(crate) type RecordEventFn = unsafe extern "C" fn(*mut c_void, *const NativeEvent) -> u32;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub(crate) struct NativeEvent {
    pub(crate) struct_bytes: u32,
    pub(crate) schema_major: u16,
    pub(crate) schema_minor: u16,
    pub(crate) event_kind: u16,
    pub(crate) api: u16,
    pub(crate) related_api: u16,
    pub(crate) domain: u16,
    pub(crate) flags: u32,
    pub(crate) stack_count: u32,
    pub(crate) sequence: u64,
    pub(crate) session_generation: u64,
    pub(crate) incident_id: u64,
    pub(crate) correlation_id: u64,
    pub(crate) qpc_begin: u64,
    pub(crate) qpc_end: u64,
    pub(crate) submitted_qpc: u64,
    pub(crate) object: u64,
    pub(crate) overlapped: u64,
    pub(crate) return_value: i64,
    pub(crate) auxiliary: u64,
    pub(crate) process_id: u32,
    pub(crate) thread_id: u32,
    pub(crate) raw_error: i32,
    pub(crate) last_error: u32,
    pub(crate) wsa_error: i32,
    pub(crate) requested_bytes: u32,
    pub(crate) completed_bytes: u32,
    pub(crate) control_code: u32,
    pub(crate) device_command: u32,
    pub(crate) stack: [u64; EVENT_STACK_CAPACITY],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct NativeCoverageRecord {
    pub(crate) struct_bytes: u32,
    pub(crate) schema_major: u16,
    pub(crate) schema_minor: u16,
    pub(crate) source: u16,
    pub(crate) classification: u16,
    pub(crate) domain: u16,
    pub(crate) reason: u16,
    pub(crate) api: u16,
    pub(crate) flags: u16,
    pub(crate) reserved: u32,
    pub(crate) session_generation: u64,
    pub(crate) qpc: u64,
    pub(crate) product_module_base: u64,
    pub(crate) resolved_address: u64,
    pub(crate) replacement_address: u64,
    pub(crate) product_module: [c_char; COVERAGE_PRODUCT_MODULE_BYTES],
    pub(crate) imported_module: [c_char; COVERAGE_IMPORTED_MODULE_BYTES],
    pub(crate) function: [c_char; COVERAGE_FUNCTION_BYTES],
}

impl NativeCoverageRecord {
    pub(crate) fn empty() -> Self {
        Self {
            struct_bytes: size_of::<Self>() as u32,
            schema_major: EVENT_SCHEMA_MAJOR,
            schema_minor: EVENT_SCHEMA_MINOR,
            source: 0,
            classification: 0,
            domain: 0,
            reason: 0,
            api: 0,
            flags: 0,
            reserved: 0,
            session_generation: 0,
            qpc: 0,
            product_module_base: 0,
            resolved_address: 0,
            replacement_address: 0,
            product_module: [0; COVERAGE_PRODUCT_MODULE_BYTES],
            imported_module: [0; COVERAGE_IMPORTED_MODULE_BYTES],
            function: [0; COVERAGE_FUNCTION_BYTES],
        }
    }
}

#[repr(C)]
pub(crate) struct NativeCoverageQuery {
    pub(crate) struct_bytes: u32,
    pub(crate) abi: AbiVersion,
    pub(crate) reserved: u32,
    pub(crate) session_generation: u64,
    pub(crate) start_index: u32,
    pub(crate) capacity: u32,
    pub(crate) returned: u32,
    pub(crate) total: u32,
    pub(crate) dropped: u64,
    pub(crate) records: *mut NativeCoverageRecord,
}

impl NativeCoverageQuery {
    pub(crate) fn new(generation: u64, records: *mut NativeCoverageRecord, capacity: u32) -> Self {
        Self {
            struct_bytes: size_of::<Self>() as u32,
            abi: AbiVersion::current(),
            reserved: 0,
            session_generation: generation,
            start_index: 0,
            capacity,
            returned: 0,
            total: 0,
            dropped: 0,
            records,
        }
    }
}

#[repr(C)]
pub(crate) struct NativeHost {
    pub(crate) struct_bytes: u32,
    pub(crate) abi: AbiVersion,
    pub(crate) context: *mut c_void,
    pub(crate) record_event: Option<RecordEventFn>,
}

impl NativeHost {
    pub(crate) fn new(context: *mut c_void, record_event: RecordEventFn) -> Self {
        Self {
            struct_bytes: size_of::<Self>() as u32,
            abi: AbiVersion::current(),
            context,
            record_event: Some(record_event),
        }
    }
}

#[repr(C)]
pub(crate) struct NativeSessionConfig {
    pub(crate) struct_bytes: u32,
    pub(crate) reserved: u32,
    pub(crate) session_generation: u64,
    pub(crate) session_id_high: u64,
    pub(crate) session_id_low: u64,
}

#[repr(C)]
pub(crate) struct NativeIncidentActivation {
    pub(crate) struct_bytes: u32,
    pub(crate) reserved: u32,
    pub(crate) session_generation: u64,
    pub(crate) incident_id: u64,
    pub(crate) until_qpc: u64,
}

impl NativeIncidentActivation {
    pub(crate) fn new(session_generation: u64, incident_id: u64, until_qpc: u64) -> Self {
        Self {
            struct_bytes: size_of::<Self>() as u32,
            reserved: 0,
            session_generation,
            incident_id,
            until_qpc,
        }
    }
}

impl NativeSessionConfig {
    pub(crate) fn new(generation: u64, session_id: SessionId) -> Self {
        Self {
            struct_bytes: size_of::<Self>() as u32,
            reserved: 0,
            session_generation: generation,
            session_id_high: session_id.high(),
            session_id_low: session_id.low(),
        }
    }
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub(crate) struct NativeStatus {
    pub(crate) struct_bytes: u32,
    pub(crate) abi: AbiVersion,
    pub(crate) state: u32,
    pub(crate) last_result: u32,
    pub(crate) system_error: u32,
    pub(crate) reserved: u32,
    pub(crate) session_generation: u64,
    pub(crate) events_emitted: u64,
    pub(crate) dropped_ring: u64,
    pub(crate) dropped_host: u64,
    pub(crate) dropped_pending: u64,
    pub(crate) hook_count: u32,
    pub(crate) module_count: u32,
    pub(crate) ring_capacity: u32,
    pub(crate) ring_depth: u32,
    pub(crate) pending_depth: u32,
    pub(crate) in_flight_hooks: u32,
    pub(crate) dropped_coverage: u64,
    pub(crate) coverage_total: u32,
    pub(crate) coverage_hooked: u32,
    pub(crate) coverage_excluded: u32,
    pub(crate) coverage_unknown: u32,
    pub(crate) coverage_dynamic: u32,
    pub(crate) coverage_capacity: u32,
    pub(crate) active_incident_id: u64,
    pub(crate) incident_until_qpc: u64,
}

impl NativeStatus {
    pub(crate) fn empty() -> Self {
        Self {
            struct_bytes: size_of::<Self>() as u32,
            abi: AbiVersion::current(),
            state: STATE_UNINITIALIZED,
            last_result: RESULT_OK,
            system_error: 0,
            reserved: 0,
            session_generation: 0,
            events_emitted: 0,
            dropped_ring: 0,
            dropped_host: 0,
            dropped_pending: 0,
            hook_count: 0,
            module_count: 0,
            ring_capacity: 0,
            ring_depth: 0,
            pending_depth: 0,
            in_flight_hooks: 0,
            dropped_coverage: 0,
            coverage_total: 0,
            coverage_hooked: 0,
            coverage_excluded: 0,
            coverage_unknown: 0,
            coverage_dynamic: 0,
            coverage_capacity: 0,
            active_incident_id: 0,
            incident_until_qpc: 0,
        }
    }
}

pub(crate) type GetAbiVersionFn = unsafe extern "C" fn(*mut AbiVersion) -> u32;
pub(crate) type InitializeFn = unsafe extern "C" fn(*const NativeHost) -> u32;
pub(crate) type StartSessionFn = unsafe extern "C" fn(*const NativeSessionConfig) -> u32;
pub(crate) type ActivateIncidentFn = unsafe extern "C" fn(*const NativeIncidentActivation) -> u32;
pub(crate) type StopSessionFn = unsafe extern "C" fn(u32) -> u32;
pub(crate) type QueryStatusFn = unsafe extern "C" fn(*mut NativeStatus) -> u32;
pub(crate) type QueryCoverageFn = unsafe extern "C" fn(*mut NativeCoverageQuery) -> u32;
pub(crate) type ShutdownFn = unsafe extern "C" fn(u32) -> u32;

#[cfg(test)]
mod tests {
    use std::mem::size_of;

    use super::NativeCoverageQuery;
    use super::NativeCoverageRecord;
    use super::NativeEvent;
    use super::NativeHost;
    use super::NativeIncidentActivation;
    use super::NativeSessionConfig;
    use super::NativeStatus;

    #[test]
    fn rust_ffi_layout_matches_the_native_header_contract() {
        assert_eq!(size_of::<NativeEvent>(), 408);
        assert_eq!(size_of::<NativeCoverageRecord>(), 320);
        assert_eq!(size_of::<NativeCoverageQuery>(), 56);
        assert_eq!(size_of::<NativeHost>(), 32);
        assert_eq!(size_of::<NativeSessionConfig>(), 32);
        assert_eq!(size_of::<NativeIncidentActivation>(), 32);
        assert_eq!(size_of::<NativeStatus>(), 144);

        let header = include_str!("../../native/include/yddr_winapi.h");
        assert!(header.contains("YDDR_WINAPI_EVENT_SCHEMA_MAJOR 1"));
        assert!(header.contains("YDDR_WINAPI_EVENT_SCHEMA_MINOR 2"));
        assert!(header.contains("YDDR_WINAPI_STACK_CAPACITY 32"));
        assert!(header.contains("YDDR_WINAPI_EVENT_FLAG_EXPECTED = 1u << 13"));
        assert!(header.contains("YDDR_WINAPI_EVENT_FLAG_DEVICE_COMMAND = 1u << 14"));
        assert!(header.contains("uint32_t device_command;"));
        assert!(header.contains("yddr_winapi_initialize"));
        assert!(header.contains("yddr_winapi_start_session"));
        assert!(header.contains("yddr_winapi_activate_incident"));
        assert!(header.contains("yddr_winapi_query_coverage"));
        assert!(header.contains("yddr_winapi_shutdown"));
    }
}
