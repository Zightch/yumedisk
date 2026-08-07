use std::collections::HashMap;
use std::sync::Mutex;

use crate::DiagnosticSessionLease;
use crate::DictionaryRecord;
use crate::EventPriority;
use crate::RecordOutcome;

const MAX_PRODUCT_STACK_FRAMES: usize = 32;
const PRODUCT_STACK_SKIP_FRAMES: u32 = 4;

#[derive(Default)]
pub(super) struct ProductStackRegistry {
    state: Mutex<StackState>,
}

#[derive(Default)]
struct StackState {
    generation: u64,
    stacks: HashMap<Vec<u64>, u64>,
}

impl ProductStackRegistry {
    pub(super) fn capture_and_record(
        &self,
        lease: &DiagnosticSessionLease,
        priority: EventPriority,
        incident: bool,
    ) -> u64 {
        let frames = capture_current_stack();
        if frames.is_empty() {
            return 0;
        }
        let mut state = self
            .state
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if state.generation != lease.generation() {
            state.generation = lease.generation();
            state.stacks.clear();
        }
        if let Some(id) = state.stacks.get(&frames) {
            return *id;
        }
        let id = lease.next_dictionary_id();
        let dictionary = match DictionaryRecord::stack(id, &frames) {
            Ok(dictionary) => dictionary,
            Err(_) => return 0,
        };
        let outcome = if incident {
            lease.record_incident_dictionary(dictionary)
        } else {
            lease.record_dictionary(priority, dictionary)
        };
        if !matches!(outcome, RecordOutcome::Queued { .. }) {
            return 0;
        }
        state.stacks.insert(frames, id);
        id
    }
}

#[cfg(windows)]
fn capture_current_stack() -> Vec<u64> {
    use windows_sys::Win32::System::Diagnostics::Debug::RtlCaptureStackBackTrace;

    let mut frames = [std::ptr::null_mut(); MAX_PRODUCT_STACK_FRAMES];
    let mut hash = 0u32;
    // SAFETY: the writable frame buffer and hash pointer remain valid for the duration of the call.
    let count = unsafe {
        RtlCaptureStackBackTrace(
            PRODUCT_STACK_SKIP_FRAMES,
            MAX_PRODUCT_STACK_FRAMES as u32,
            frames.as_mut_ptr(),
            &mut hash,
        )
    } as usize;
    frames[..count.min(frames.len())]
        .iter()
        .map(|frame| *frame as usize as u64)
        .filter(|frame| *frame != 0)
        .collect()
}

#[cfg(not(windows))]
fn capture_current_stack() -> Vec<u64> {
    Vec::new()
}

#[cfg(all(test, windows))]
mod tests {
    use super::capture_current_stack;

    #[test]
    fn current_thread_stack_capture_returns_raw_addresses() {
        let frames = capture_current_stack();
        assert!(!frames.is_empty());
        assert!(frames.iter().all(|frame| *frame != 0));
    }
}
