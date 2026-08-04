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
pub(crate) const EVENT_SCHEMA_MINOR: u16 = 0;
pub(crate) const EVENT_STACK_CAPACITY: usize = 32;

pub(crate) type RecordEventFn = unsafe extern "C" fn(*mut c_void, *const NativeEvent) -> u32;

#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct NativeEvent {
    pub(crate) struct_bytes: u32,
    pub(crate) schema_major: u16,
    pub(crate) schema_minor: u16,
    pub(crate) event_kind: u16,
    pub(crate) api: u16,
    pub(crate) related_api: u16,
    pub(crate) reserved0: u16,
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
    pub(crate) reserved1: u32,
    pub(crate) stack: [u64; EVENT_STACK_CAPACITY],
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
        }
    }
}

pub(crate) type GetAbiVersionFn = unsafe extern "C" fn(*mut AbiVersion) -> u32;
pub(crate) type InitializeFn = unsafe extern "C" fn(*const NativeHost) -> u32;
pub(crate) type StartSessionFn = unsafe extern "C" fn(*const NativeSessionConfig) -> u32;
pub(crate) type StopSessionFn = unsafe extern "C" fn(u32) -> u32;
pub(crate) type QueryStatusFn = unsafe extern "C" fn(*mut NativeStatus) -> u32;
pub(crate) type ShutdownFn = unsafe extern "C" fn(u32) -> u32;

#[cfg(test)]
mod tests {
    use std::mem::size_of;

    use super::NativeEvent;
    use super::NativeHost;
    use super::NativeSessionConfig;
    use super::NativeStatus;

    #[test]
    fn rust_ffi_layout_matches_the_native_header_contract() {
        assert_eq!(size_of::<NativeEvent>(), 408);
        assert_eq!(size_of::<NativeHost>(), 32);
        assert_eq!(size_of::<NativeSessionConfig>(), 32);
        assert_eq!(size_of::<NativeStatus>(), 96);

        let header = include_str!("../../native/include/yddr_winapi.h");
        assert!(header.contains("YDDR_WINAPI_EVENT_SCHEMA_MAJOR 1"));
        assert!(header.contains("YDDR_WINAPI_STACK_CAPACITY 32"));
        assert!(header.contains("yddr_winapi_initialize"));
        assert!(header.contains("yddr_winapi_start_session"));
        assert!(header.contains("yddr_winapi_shutdown"));
    }
}
