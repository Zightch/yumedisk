use std::collections::HashMap;
use std::ffi::c_void;
use std::mem::size_of;
use std::sync::Mutex;

use super::abi::EVENT_SCHEMA_MAJOR;
use super::abi::EVENT_SCHEMA_MINOR;
use super::abi::EVENT_STACK_CAPACITY;
use super::abi::NativeEvent;
use super::abi::RESULT_ABI_MISMATCH;
use super::abi::RESULT_INVALID_ARGUMENT;
use super::abi::RESULT_INVALID_STATE;
use super::abi::RESULT_OK;
use crate::DictionaryRecord;
use crate::EventHeader;
use crate::EventPriority;
use crate::EventRecord;
use crate::ProviderSession;
use crate::RecordOutcome;
use crate::WinApiEvent;
use crate::WinApiId;
use crate::schema::encode_winapi_event;
use crate::schema::provider;
use crate::winapi_event_flag;

pub(crate) struct BridgeState {
    session: Mutex<Option<BridgeSession>>,
}

impl BridgeState {
    pub(crate) fn leaked() -> &'static Self {
        Box::leak(Box::new(Self {
            session: Mutex::new(None),
        }))
    }

    pub(crate) fn start(&self, session: ProviderSession) -> Result<(), &'static str> {
        let mut current = self
            .session
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if current.is_some() {
            return Err("WinAPI bridge already has an active provider session");
        }
        *current = Some(BridgeSession {
            session,
            stacks: HashMap::new(),
            next_stack_id: 1,
        });
        Ok(())
    }

    pub(crate) fn stop(&self) {
        *self
            .session
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner) = None;
    }

    pub(crate) fn context_ptr(&'static self) -> *mut c_void {
        std::ptr::from_ref(self).cast_mut().cast()
    }
}

struct BridgeSession {
    session: ProviderSession,
    stacks: HashMap<Vec<u64>, u64>,
    next_stack_id: u64,
}

impl BridgeSession {
    fn record(&mut self, native: &NativeEvent) -> RecordOutcome {
        if native.session_generation != self.session.info().generation {
            return RecordOutcome::StaleGeneration;
        }
        let priority = if native.raw_error != 0
            || native.incident_id != 0
            || native.flags & winapi_event_flag::FAILED != 0
        {
            EventPriority::Critical
        } else {
            EventPriority::Normal
        };
        let stack_id = self.record_stack(priority, native);
        let mut header = EventHeader::new(provider::WINAPI, native.event_kind);
        header.session_generation = native.session_generation;
        header.monotonic_ticks = native.qpc_end;
        header.duration_ticks = native.qpc_end.saturating_sub(native.qpc_begin);
        header.process_id = native.process_id;
        header.thread_id = native.thread_id;
        header.incident_id = native.incident_id;
        header.stack_id = stack_id;
        header.result_code = native.return_value;
        let payload = encode_winapi_event(WinApiEvent {
            api: WinApiId::from_raw(native.api),
            related_api: WinApiId::from_raw(native.related_api),
            flags: native.flags,
            native_sequence: native.sequence,
            correlation_id: native.correlation_id,
            qpc_begin: native.qpc_begin,
            qpc_end: native.qpc_end,
            submitted_qpc: native.submitted_qpc,
            object: native.object,
            overlapped: native.overlapped,
            auxiliary: native.auxiliary,
            raw_error: native.raw_error,
            last_error: native.last_error,
            wsa_error: native.wsa_error,
            requested_bytes: native.requested_bytes,
            completed_bytes: native.completed_bytes,
            control_code: native.control_code,
        });
        let event =
            EventRecord::new(header, payload).expect("fixed WinAPI payload must be bounded");
        self.session.record_event(priority, event)
    }

    fn record_stack(&mut self, priority: EventPriority, native: &NativeEvent) -> u64 {
        let count = usize::try_from(native.stack_count)
            .unwrap_or(EVENT_STACK_CAPACITY)
            .min(EVENT_STACK_CAPACITY);
        if count == 0 {
            return 0;
        }
        let frames = native.stack[..count].to_vec();
        if let Some(id) = self.stacks.get(&frames) {
            return *id;
        }
        let id = self.next_stack_id;
        self.next_stack_id = self.next_stack_id.saturating_add(1).max(1);
        let dictionary = match DictionaryRecord::stack(id, &frames) {
            Ok(dictionary) => dictionary,
            Err(_) => return 0,
        };
        if !matches!(
            self.session.record_dictionary(priority, dictionary),
            RecordOutcome::Queued { .. }
        ) {
            return 0;
        }
        self.stacks.insert(frames, id);
        id
    }
}

pub(crate) unsafe extern "C" fn record_event_callback(
    context: *mut c_void,
    event: *const NativeEvent,
) -> u32 {
    if context.is_null() || event.is_null() {
        return RESULT_INVALID_ARGUMENT;
    }
    // SAFETY: the native observer passes back the process-lifetime BridgeState pointer supplied
    // during initialization and a readable event for the duration of this callback.
    let (bridge, native) = unsafe { (&*context.cast::<BridgeState>(), &*event) };
    if native.struct_bytes as usize != size_of::<NativeEvent>()
        || native.schema_major != EVENT_SCHEMA_MAJOR
        || native.schema_minor > EVENT_SCHEMA_MINOR
        || native.reserved0 != 0
        || native.reserved1 != 0
    {
        return RESULT_ABI_MISMATCH;
    }
    let mut session = bridge
        .session
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    let Some(session) = session.as_mut() else {
        return RESULT_INVALID_STATE;
    };
    match session.record(native) {
        RecordOutcome::Queued { .. } => RESULT_OK,
        RecordOutcome::StaleGeneration => RESULT_ABI_MISMATCH,
        _ => RESULT_INVALID_STATE,
    }
}
