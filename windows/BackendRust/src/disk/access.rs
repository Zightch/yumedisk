//! Media access is serialized by DiskState. Guards never hold the mutex during I/O.

use super::{DiskInner, lock_state, staging::CommitPiece};
use std::thread::{self, ThreadId};

#[derive(Default, PartialEq, Eq)]
enum CommitPhase {
    #[default]
    Idle,
    Draining,
    Writing {
        start: u64,
        end: u64,
    },
    Exclusive,
}

#[derive(Default)]
pub(super) struct MediaAccess {
    sources: usize,
    copies: usize,
    // AK's write worker owns both batch contexts, including final release
    // during shutdown. Keep counts per worker so an unrelated producer cannot
    // use someone else's outstanding target to bypass backpressure.
    targets: Vec<(ThreadId, usize)>,
    phase: CommitPhase,
}

impl MediaAccess {
    fn can_copy(&self, offset: u64, length: u64) -> bool {
        // A read batch may fall back to copying after borrowing an address.
        // Let it finish until the last source is returned, then close admission.
        self.targets.is_empty()
            && match self.phase {
                CommitPhase::Idle => true,
                CommitPhase::Draining => self.sources != 0,
                // Both ranges were bounds-checked before admission. Only a normal
                // ByteIO commit without direct targets can share the disk this way.
                CommitPhase::Writing { start, end } => offset >= end || offset + length <= start,
                CommitPhase::Exclusive => false,
            }
    }

    pub(super) fn borrow_source(&mut self) -> bool {
        if self.phase != CommitPhase::Idle || !self.targets.is_empty() {
            return false;
        }
        self.sources += 1;
        true
    }

    pub(super) fn borrow_target(&mut self) -> bool {
        if self.phase != CommitPhase::Idle || self.sources != 0 || self.copies != 0 {
            return false;
        }
        let worker = thread::current().id();
        if let Some((_, count)) = self.targets.iter_mut().find(|(id, _)| *id == worker) {
            *count += 1;
        } else {
            self.targets.push((worker, 1));
        }
        true
    }

    pub(super) fn owns_target(&self) -> bool {
        let worker = thread::current().id();
        self.targets.iter().any(|(id, _)| *id == worker)
    }

    fn busy(&self, include_copies: bool) -> bool {
        self.sources != 0 || !self.targets.is_empty() || (include_copies && self.copies != 0)
    }
}

impl DiskInner {
    pub(crate) fn release_read_sources(&self, count: u32) {
        let mut state = lock_state(self);
        state.access.sources = state.access.sources.saturating_sub(count as usize);
        self.state_cv.notify_all();
    }

    pub(crate) fn release_write_targets(&self, count: u32) {
        let worker = thread::current().id();
        let mut state = lock_state(self);
        let targets = &mut state.access.targets;
        if let Some(i) = targets.iter().position(|(id, _)| *id == worker) {
            let remaining = targets[i].1.saturating_sub(count as usize);
            if remaining == 0 {
                targets.swap_remove(i);
            } else {
                targets[i].1 = remaining;
            }
            self.state_cv.notify_all();
        }
    }

    pub(super) fn wait_media_idle(&self) {
        let mut state = lock_state(self);
        while state.access.busy(true) || state.access.phase != CommitPhase::Idle {
            state = self.wait_state(state);
        }
    }
}

pub(super) struct MediaWriteGuard<'a>(&'a DiskInner);

impl<'a> MediaWriteGuard<'a> {
    // The single per-disk commit worker is the only writer here.
    pub(super) fn acquire(disk: &'a DiskInner, piece: Option<&CommitPiece>) -> Option<Self> {
        let mut state = lock_state(disk);
        debug_assert!(state.access.phase == CommitPhase::Idle);
        state.access.phase = CommitPhase::Draining;
        while state.lifecycle.detach_pending()
            || (!state.tearing_down() && state.access.busy(disk.direct_target_supported))
        {
            state = disk.wait_state(state);
        }
        if state.tearing_down() {
            state.access.phase = CommitPhase::Idle;
            disk.state_cv.notify_all();
            return None;
        }
        state.access.phase = match piece {
            Some(piece) if !disk.direct_target_supported => CommitPhase::Writing {
                start: piece.offset_bytes,
                end: piece.offset_bytes + piece.data.payload().len() as u64,
            },
            _ => CommitPhase::Exclusive,
        };
        Some(Self(disk))
    }
}

impl Drop for MediaWriteGuard<'_> {
    fn drop(&mut self) {
        let mut state = lock_state(self.0);
        state.access.phase = CommitPhase::Idle;
        self.0.state_cv.notify_all();
    }
}

pub(super) struct MediaCopyGuard<'a>(&'a DiskInner);

impl<'a> MediaCopyGuard<'a> {
    pub(super) fn acquire(disk: &'a DiskInner, offset: u64, length: u64) -> Option<Self> {
        let mut state = lock_state(disk);
        while state.lifecycle.live() && !state.access.can_copy(offset, length) {
            state = disk.wait_state(state);
        }
        if !state.lifecycle.live() {
            return None;
        }
        state.access.copies += 1;
        Some(Self(disk))
    }
}

impl Drop for MediaCopyGuard<'_> {
    fn drop(&mut self) {
        let mut state = lock_state(self.0);
        state.access.copies -= 1;
        self.0.state_cv.notify_all();
    }
}
