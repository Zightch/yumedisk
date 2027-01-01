//! Local retirement and explicit or session-driven removal.
use std::sync::Arc;

use super::staging::StagedRecord;
use super::{DiskInner, DiskLifecycle, StopState, lock_state};
use crate::appkernel::{AK_STATUS_NOT_FOUND, AK_STATUS_SUCCESS, AK_STATUS_UNSUCCESSFUL};
use crate::error::BackendError;
use crate::session::SessionInner;
use crate::{RemoveError, RemovePolicy};

fn restore_after_failure(
    disk: &DiskInner,
    session: &Arc<SessionInner>,
    records: std::collections::BTreeMap<u64, StagedRecord>,
    error: BackendError,
) -> RemoveError {
    let mut state = lock_state(disk);
    state.staging.restore_all(records);
    state.lifecycle = DiskLifecycle::Detached;
    disk.state_cv.notify_all();
    drop(state);
    session.log_line(format!(
        "disk {} remove-pending failed: {error}",
        disk.device_id
    ));
    RemoveError::RemoveFailed(AK_STATUS_UNSUCCESSFUL)
}

impl DiskInner {
    pub(crate) fn force_discard_local(&self) {
        if !lock_state(self).commit_exit {
            self.shutdown_commit_thread();
        }
        let records = {
            let mut state = lock_state(self);
            state.lifecycle = DiskLifecycle::Closed;
            state.stop = StopState::Live;
            state.staging.take_all()
        };
        self.callbacks.discard_pending();
        drop(records);
        let _state = lock_state(self);
        self.state_cv.notify_all();
    }

    // ---- removal / close teardown ----

    pub(crate) fn teardown(
        &self,
        policy: RemovePolicy,
        closing_session: bool,
    ) -> Result<bool, RemoveError> {
        let Some(session) = self.session_arc() else {
            return Err(RemoveError::SessionClosing);
        };
        let (handle, old_stop) = {
            let mut state = lock_state(self);
            loop {
                if state.lifecycle == DiskLifecycle::Closed {
                    return Ok(false);
                }
                if state.lifecycle.creating() {
                    return Err(RemoveError::DiskCreating);
                }
                if !closing_session && !session.is_open() {
                    return Err(RemoveError::SessionClosing);
                }
                if matches!(state.lifecycle, DiskLifecycle::Removing(_)) {
                    state = self.wait_state(state);
                    continue;
                }
                if closing_session {
                    // Session is already Closing, so another remove cannot enter.
                    // Drain queued commits before marking the disk Removing.
                    drop(state);
                    self.shutdown_commit_thread();
                    state = lock_state(self);
                }
                let handle = state.lifecycle.handle();
                state.lifecycle = DiskLifecycle::Removing(handle);
                self.state_cv.notify_all();
                break (handle, std::mem::replace(&mut state.stop, StopState::Live));
            }
        };

        if let Some(handle) = handle {
            let status = session.backend.remove_disk(handle);
            let mut state = lock_state(self);
            if state.lifecycle.detach_pending()
                && !matches!(status, AK_STATUS_SUCCESS | AK_STATUS_NOT_FOUND)
            {
                state.lifecycle = DiskLifecycle::Running(handle);
                state.stop = old_stop;
                self.state_cv.notify_all();
                return Err(RemoveError::RemoveFailed(status));
            }
            state.lifecycle = DiskLifecycle::Removing(None);
            self.state_cv.notify_all();
        }

        if !closing_session {
            self.shutdown_commit_thread();
        }
        self.wait_media_idle();

        let records = lock_state(self).staging.take_all();
        let is_page = self.is_page();
        match policy {
            RemovePolicy::Discard => {
                if is_page {
                    if let Err(error) = self.callbacks.flush_page() {
                        return Err(restore_after_failure(self, &session, records, error));
                    }
                }
                self.callbacks.discard_pending();
            }
            RemovePolicy::Adopt => {
                let writes: Vec<(u64, Vec<u8>)> = records
                    .values()
                    .map(|r| (r.offset_bytes, r.data.payload().to_vec()))
                    .collect();
                /* Page with no staged records has nothing to adopt; its
                 * section writes are synchronized by flush_page below. */
                if is_page && writes.is_empty() {
                    if let Err(error) = self.callbacks.flush_page() {
                        return Err(restore_after_failure(self, &session, records, error));
                    }
                } else {
                    if let Err(error) = self.callbacks.adopt_pending(writes) {
                        return Err(restore_after_failure(self, &session, records, error));
                    }
                    if is_page {
                        if let Err(error) = self.callbacks.flush_page() {
                            return Err(restore_after_failure(self, &session, records, error));
                        }
                    }
                }
            }
        }
        drop(records);

        {
            let mut state = lock_state(self);
            state.lifecycle = DiskLifecycle::Closed;
            state.stop = StopState::Live;
            self.state_cv.notify_all();
        }
        session.remove_disk_entry(self);
        Ok(true)
    }
}
