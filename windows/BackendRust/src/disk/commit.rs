//! One lazy worker per disk. Never perform media I/O under the disk lock.
use super::{DiskInner, DiskState, access::MediaWriteGuard, lock_state, staging::Scope};
use crate::Event;
use crate::appkernel::{AK_STATUS_INSUFFICIENT_RESOURCES, AK_STATUS_SUCCESS, AkStatus};
use std::sync::{Arc, MutexGuard};

pub(super) enum CommitJob {
    CommitEvent { event_id: u64 },
    StopResult { attempt: u32, status: AkStatus },
}

fn run_commit_worker(inner: Arc<DiskInner>) {
    loop {
        let job = {
            let mut state = lock_state(&inner);
            loop {
                // Preserve terminal decisions while AkRemoveDisk can still fail.
                if state.lifecycle.detach_pending() {
                    state = inner.wait_state(state);
                    continue;
                }
                if let Some(job) = state.commit_jobs.pop_front() {
                    break Some(job);
                }
                if state.commit_exit {
                    break None;
                }
                state = inner.wait_state(state);
            }
        };
        let Some(job) = job else {
            return;
        };
        match job {
            CommitJob::CommitEvent { event_id } => inner.write_staged(Scope::Event(event_id)),
            CommitJob::StopResult { attempt, status } => {
                inner.commit_stop_result(attempt, status);
                inner.finish_stop_result(attempt, status);
            }
        }
    }
}

impl DiskInner {
    pub(super) fn enqueue_commit(
        self: &Arc<Self>,
        mut state: MutexGuard<'_, DiskState>,
        job: CommitJob,
    ) {
        if state.commit_thread.is_none() {
            let disk = Arc::clone(self);
            let result = std::thread::Builder::new()
                .name(format!("backend-commit-{}", self.device_id))
                .spawn(move || run_commit_worker(disk));
            let Ok(handle) = result else {
                // A confirmed write is still owned by staging. Never panic across the AK callback.
                state.commit_exit = true;
                state.staging.mark(Scope::All, false);
                drop(state);
                if let Some(session) = self.session_arc() {
                    session.enqueue_event(Event::SessionBroken {
                        status: AK_STATUS_INSUFFICIENT_RESOURCES,
                    });
                }
                return;
            };
            state.commit_thread = Some(handle);
        }
        state.commit_jobs.push_back(job);
        self.state_cv.notify_all();
    }

    fn write_staged(&self, scope: Scope) {
        loop {
            let piece = {
                let state = lock_state(self);
                state.staging.pieces(scope).next()
            };
            let Some(piece) = piece else { return };
            let Some(_guard) = MediaWriteGuard::acquire(self, Some(&piece)) else {
                lock_state(self).staging.mark(scope, false);
                self.state_cv.notify_all();
                return;
            };
            let result = self.write_storage(piece.offset_bytes, piece.data.payload());
            let mut state = lock_state(self);
            if result.is_err() {
                state.staging.mark(scope, false);
                self.state_cv.notify_all();
                return;
            }
            state.staging.finish(piece.ordinal);
            self.state_cv.notify_all();
        }
    }

    fn commit_stop_result(&self, attempt: u32, status: AkStatus) {
        if status != AK_STATUS_SUCCESS {
            let mut state = lock_state(self);
            if !state.matches_stop(attempt) {
                return;
            }
            state.staging.mark(Scope::All, true);
            drop(state);
            self.write_staged(Scope::All);
            return;
        }
        let Some(_guard) = MediaWriteGuard::acquire(self, None) else {
            return;
        };
        let pieces = {
            let mut state = lock_state(self);
            if !state.matches_stop(attempt) {
                return;
            }
            state.staging.mark(Scope::All, true);
            state.staging.pieces(Scope::All).collect::<Vec<_>>()
        };
        let writes = pieces
            .iter()
            .map(|p| (p.offset_bytes, p.data.payload().to_vec()))
            .collect();
        let result = self
            .callbacks
            .adopt_pending(writes)
            .map_err(|_| byteio::Status::IoError);
        let mut state = lock_state(self);
        if result.is_ok() {
            for piece in pieces {
                state.staging.finish(piece.ordinal);
            }
        } else {
            state.staging.mark(Scope::All, false);
        }
        self.state_cv.notify_all();
    }

    pub(crate) fn shutdown_commit_thread(&self) {
        let handle = {
            let mut state = lock_state(self);
            state.commit_exit = true;
            self.state_cv.notify_all();
            state.commit_thread.take()
        };
        if let Some(handle) = handle {
            let _ = handle.join();
        }
    }
}
