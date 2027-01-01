//! Slot I/O admission, read overlay and write completion.
use super::{
    DiskInner, StoredAccess,
    access::MediaCopyGuard,
    commit::CommitJob,
    lock_state,
    staging::{Scope, SlotData},
};
use crate::appkernel::{
    AK_STATUS_ACCESS_DENIED, AK_STATUS_CANCELLED, AK_STATUS_INVALID_PARAMETER,
    AK_STATUS_NOT_SUPPORTED, AK_STATUS_SUCCESS, AK_STATUS_UNSUCCESSFUL, AkStatus,
};
use byteio::Status as ByteIoStatus;

fn map_byteio_status(status: ByteIoStatus) -> AkStatus {
    match status {
        ByteIoStatus::InvalidArgument | ByteIoStatus::OutOfRange => AK_STATUS_INVALID_PARAMETER,
        ByteIoStatus::ReadOnly => AK_STATUS_ACCESS_DENIED,
        ByteIoStatus::Unsupported => AK_STATUS_NOT_SUPPORTED,
        _ => AK_STATUS_UNSUCCESSFUL,
    }
}
use std::sync::Arc;

impl DiskInner {
    // ---- read path ----

    pub(crate) fn read_bytes(&self, offset: u64, out: &mut [u8]) -> Result<(), AkStatus> {
        let size = self.size_bytes();
        if offset
            .checked_add(out.len() as u64)
            .is_none_or(|end| end > size)
        {
            return Err(AK_STATUS_INVALID_PARAMETER);
        }
        let _copy = MediaCopyGuard::acquire(self, offset, out.len() as u64)
            .ok_or(AK_STATUS_CANCELLED)?;
        if let Err(status) = self.read_storage(offset, out) {
            return Err(map_byteio_status(status));
        }
        let state = lock_state(self);
        state.staging.overlay_read(offset, out);
        Ok(())
    }

    pub(crate) fn read_source(&self, offset: u64, length: usize) -> Result<*const u8, AkStatus> {
        if length == 0 {
            return Err(AK_STATUS_NOT_SUPPORTED);
        }
        let size = self.size_bytes();
        if offset
            .checked_add(length as u64)
            .is_none_or(|end| end > size)
        {
            return Err(AK_STATUS_INVALID_PARAMETER);
        }
        if !matches!(self.access, StoredAccess::Slot(_)) {
            return Err(AK_STATUS_NOT_SUPPORTED);
        }
        let Some(pointer) = self.callbacks.source_ptr(offset, length) else {
            return Err(AK_STATUS_NOT_SUPPORTED);
        };
        if pointer.is_null() {
            return Err(AK_STATUS_NOT_SUPPORTED);
        }
        let mut state = lock_state(self);
        if !state.lifecycle.live()
            || state.staging.backpressured()
            || state.staging.overlaps(offset, length as u64)
            || !state.access.borrow_source()
        {
            return Err(AK_STATUS_NOT_SUPPORTED);
        }
        Ok(pointer)
    }

    // ---- direct write path ----

    pub(crate) fn write_target(&self, offset: u64, length: usize) -> Result<*mut u8, AkStatus> {
        if length == 0 {
            return Err(AK_STATUS_NOT_SUPPORTED);
        }
        let size = self.size_bytes();
        if offset
            .checked_add(length as u64)
            .is_none_or(|end| end > size)
        {
            return Err(AK_STATUS_INVALID_PARAMETER);
        }
        if !matches!(self.access, StoredAccess::Slot(_)) {
            return Err(AK_STATUS_NOT_SUPPORTED);
        }
        let Some(pointer) = self.callbacks.target_ptr(offset, length) else {
            return Err(AK_STATUS_NOT_SUPPORTED);
        };
        if pointer.is_null() {
            return Err(AK_STATUS_NOT_SUPPORTED);
        }
        let mut state = lock_state(self);
        if !self.accepts_new_writes_locked(&state) {
            return Err(AK_STATUS_CANCELLED);
        }
        if state.staging.backpressured()
            || state.staging.overlaps(offset, length as u64)
            || !state.access.borrow_target()
        {
            return Err(AK_STATUS_NOT_SUPPORTED);
        }
        Ok(pointer)
    }

    pub(crate) fn stage_write_fragment(
        &self,
        event_id: u64,
        seq: u32,
        total_seq: u32,
        offset_bytes: u64,
        data_length: u32,
        take_slot: impl FnOnce() -> SlotData,
    ) -> Result<(), AkStatus> {
        if total_seq == 0 || seq >= total_seq {
            return Err(AK_STATUS_INVALID_PARAMETER);
        }
        let size = self.size_bytes();
        if offset_bytes
            .checked_add(u64::from(data_length))
            .is_none_or(|end| end > size)
        {
            return Err(AK_STATUS_INVALID_PARAMETER);
        }
        let mut state = lock_state(self);
        loop {
            if !self.accepts_new_writes_locked(&state) {
                return Err(AK_STATUS_CANCELLED);
            }
            if !state.staging.validate_stage(event_id, seq, total_seq) {
                return Err(AK_STATUS_INVALID_PARAMETER);
            }
            // Do not wait for this worker's next ACK, lease release or Closed[].
            if !state.staging.backpressured()
                || state.access.owns_target()
                || !state.staging.has_commit()
            {
                break;
            }
            state = self.wait_state(state);
        }

        let data = Arc::new(take_slot());
        state
            .staging
            .insert(event_id, seq, total_seq, offset_bytes, data);
        Ok(())
    }

    pub(crate) fn write_event_finished(&self, event_id: u64, status: AkStatus) {
        if status == AK_STATUS_SUCCESS {
            let Some(inner) = self.arc() else {
                return;
            };
            let mut state = lock_state(self);
            let can_commit =
                !state.commit_exit && (state.lifecycle.live() || state.lifecycle.detach_pending());
            if can_commit && state.staging.mark(Scope::Event(event_id), true) {
                inner.enqueue_commit(state, CommitJob::CommitEvent { event_id });
            }
        } else {
            let mut state = lock_state(self);
            state.staging.reject_event(event_id);
            self.state_cv.notify_all();
        }
    }
}
