use std::collections::HashMap;
use std::ops::Range;
use std::time::{Duration, Instant};

use super::entry::{
    PreWriteEntry, PreWriteFlushCause, PreWriteLifecycle, PreWriteLookup, PreWriteReservation,
    PreWriteReservationKind, PreWriteSnapshot,
};
use super::ranges::{apply_patch, merge_covered_range};
use crate::CacheError;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum MergeOrCreateResult {
    Merged {
        is_new: bool,
        became_full_block: bool,
    },
    Full,
}

#[cfg(any(test, feature = "test-hooks"))]
#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct PreWriteEntrySnapshot {
    pub(crate) block_index: u64,
    pub(crate) valid_len: usize,
    pub(crate) lifecycle: PreWriteLifecycle,
    pub(crate) first_write_at: Instant,
    pub(crate) is_full_block: bool,
    pub(crate) has_reservation: bool,
}

#[derive(Debug)]
pub(crate) struct PreWriteCatalog {
    block_size: usize,
    slots: usize,
    next_reservation_id: u64,
    entries: HashMap<u64, PreWriteEntry>,
}

impl PreWriteCatalog {
    pub(crate) fn new(block_size: usize, slots: usize) -> Result<Self, CacheError> {
        if block_size == 0 {
            return Err(CacheError::InvalidConfig(
                "block_size_bytes must be greater than 0",
            ));
        }
        if slots == 0 {
            return Err(CacheError::InvalidConfig(
                "pre_write_slots must be greater than 0",
            ));
        }
        Ok(Self {
            block_size,
            slots,
            next_reservation_id: 1,
            entries: HashMap::new(),
        })
    }

    pub(crate) fn len(&self) -> usize {
        self.entries.len()
    }

    pub(crate) fn block_indices(&self) -> impl Iterator<Item = u64> + '_ {
        self.entries.keys().copied()
    }

    pub(crate) fn has_capacity_for_new_entry(&self) -> bool {
        self.entries.len() < self.slots
    }

    pub(crate) fn lookup(&self, block_index: u64) -> Option<PreWriteLookup> {
        self.entries
            .get(&block_index)
            .map(|entry| entry.lookup(self.block_size))
    }

    pub(crate) fn merge_or_create(
        &mut self,
        block_index: u64,
        valid_len: usize,
        patch_range: Range<usize>,
        patch_slice: &[u8],
        now: Instant,
    ) -> Result<MergeOrCreateResult, CacheError> {
        let was_new = !self.entries.contains_key(&block_index);
        if was_new && !self.has_capacity_for_new_entry() {
            return Ok(MergeOrCreateResult::Full);
        }

        let entry = self
            .entries
            .entry(block_index)
            .or_insert_with(|| PreWriteEntry::new(self.block_size, valid_len, now));
        if entry.active_reservation.is_some() {
            return Err(CacheError::InvariantViolation(
                "pre_write merge attempted while reservation is active",
            ));
        }
        apply_patch(&mut entry.data, patch_range.clone(), patch_slice)?;
        merge_covered_range(&mut entry.covered_ranges, patch_range);
        entry.valid_len = valid_len;
        let became_full_block = entry.is_full_block(self.block_size);
        entry.lifecycle = if became_full_block {
            PreWriteLifecycle::FullPendingPromote
        } else {
            PreWriteLifecycle::OpenPartial
        };
        Ok(MergeOrCreateResult::Merged {
            is_new: was_new,
            became_full_block,
        })
    }

    pub(crate) fn reserve_read_materialize(
        &mut self,
        block_index: u64,
    ) -> Result<Option<(PreWriteReservation, PreWriteSnapshot)>, CacheError> {
        let reservation_id = self.next_reservation_id;
        let Some(entry) = self.entries.get_mut(&block_index) else {
            return Ok(None);
        };
        if entry.active_reservation.is_some() {
            return Ok(None);
        }
        let reservation = PreWriteReservation {
            block_index,
            reservation_id,
            kind: PreWriteReservationKind::ReadMaterialize,
        };
        self.next_reservation_id += 1;
        entry.lifecycle = PreWriteLifecycle::ReservedForReadMaterialize;
        entry.active_reservation = Some(reservation);
        Ok(Some((reservation, entry.snapshot(block_index))))
    }

    pub(crate) fn reserve_flush_submit(
        &mut self,
        block_index: u64,
        cause: PreWriteFlushCause,
    ) -> Result<Option<(PreWriteReservation, PreWriteSnapshot)>, CacheError> {
        let reservation_id = self.next_reservation_id;
        let Some(entry) = self.entries.get_mut(&block_index) else {
            return Ok(None);
        };
        if entry.active_reservation.is_some() {
            return Ok(None);
        }
        let reservation = PreWriteReservation {
            block_index,
            reservation_id,
            kind: PreWriteReservationKind::FlushSubmit { cause },
        };
        self.next_reservation_id += 1;
        entry.lifecycle = PreWriteLifecycle::ReservedForFlushSubmit;
        entry.active_reservation = Some(reservation);
        Ok(Some((reservation, entry.snapshot(block_index))))
    }

    pub(crate) fn finish_read_materialize(
        &mut self,
        block_index: u64,
        reservation_id: u64,
    ) -> Result<(), CacheError> {
        self.finish_and_remove(
            block_index,
            reservation_id,
            PreWriteReservationKind::ReadMaterialize,
        )
    }

    pub(crate) fn finish_flush_submit(
        &mut self,
        block_index: u64,
        reservation_id: u64,
    ) -> Result<(), CacheError> {
        let entry = self
            .entries
            .get(&block_index)
            .ok_or(CacheError::InvariantViolation(
                "pre_write entry missing during temp drain finalize",
            ))?;
        match entry.active_reservation {
            Some(PreWriteReservation {
                reservation_id: id,
                kind: PreWriteReservationKind::FlushSubmit { .. },
                ..
            }) if id == reservation_id => {}
            _ => {
                return Err(CacheError::InvariantViolation(
                    "pre_write temp drain finalize reservation mismatch",
                ));
            }
        }
        let removed = self.entries.remove(&block_index);
        debug_assert!(removed.is_some());
        Ok(())
    }

    pub(crate) fn cancel_reservation(
        &mut self,
        block_index: u64,
        reservation_id: u64,
    ) -> Result<(), CacheError> {
        let entry = self
            .entries
            .get_mut(&block_index)
            .ok_or(CacheError::InvariantViolation(
                "pre_write entry missing during reservation cancel",
            ))?;
        let reservation = entry
            .active_reservation
            .ok_or(CacheError::InvariantViolation(
                "pre_write reservation missing during cancel",
            ))?;
        if reservation.reservation_id != reservation_id {
            return Err(CacheError::InvariantViolation(
                "pre_write reservation id mismatch during cancel",
            ));
        }
        entry.active_reservation = None;
        entry.lifecycle = if entry.is_full_block(self.block_size) {
            PreWriteLifecycle::FullPendingPromote
        } else {
            PreWriteLifecycle::OpenPartial
        };
        Ok(())
    }

    pub(crate) fn select_reclaim_candidates(&self) -> Vec<u64> {
        let mut candidates = self
            .entries
            .iter()
            .filter(|(_, entry)| entry.active_reservation.is_none())
            .map(|(&block_index, entry)| (block_index, entry.first_write_at))
            .collect::<Vec<_>>();
        candidates.sort_by_key(|(_, first_write_at)| *first_write_at);
        candidates
            .into_iter()
            .map(|(block_index, _)| block_index)
            .collect()
    }

    pub(crate) fn select_expired_candidates(&self, now: Instant, ttl: Duration) -> Vec<u64> {
        let mut full = Vec::new();
        let mut partial = Vec::new();
        for (&block_index, entry) in &self.entries {
            if entry.active_reservation.is_some() {
                continue;
            }
            if entry.is_full_block(self.block_size) {
                full.push((block_index, entry.first_write_at));
            } else {
                if now.duration_since(entry.first_write_at) < ttl {
                    continue;
                }
                partial.push((block_index, entry.first_write_at));
            }
        }
        full.sort_by_key(|(_, first_write_at)| *first_write_at);
        partial.sort_by_key(|(_, first_write_at)| *first_write_at);
        full.into_iter()
            .chain(partial)
            .map(|(block_index, _)| block_index)
            .collect()
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub(crate) fn debug_snapshot(&self) -> Vec<PreWriteEntrySnapshot> {
        let mut snapshot = self
            .entries
            .iter()
            .map(|(&block_index, entry)| PreWriteEntrySnapshot {
                block_index,
                valid_len: entry.valid_len,
                lifecycle: entry.lifecycle,
                first_write_at: entry.first_write_at,
                is_full_block: entry.is_full_block(self.block_size),
                has_reservation: entry.active_reservation.is_some(),
            })
            .collect::<Vec<_>>();
        snapshot.sort_by_key(|entry| entry.block_index);
        snapshot
    }

    pub(crate) fn is_quiescent(&self) -> bool {
        self.entries.is_empty()
    }

    fn finish_and_remove(
        &mut self,
        block_index: u64,
        reservation_id: u64,
        kind: PreWriteReservationKind,
    ) -> Result<(), CacheError> {
        let entry = self
            .entries
            .get(&block_index)
            .ok_or(CacheError::InvariantViolation(
                "pre_write entry missing during reservation finalize",
            ))?;
        match entry.active_reservation {
            Some(PreWriteReservation {
                reservation_id: id,
                kind: reservation_kind,
                ..
            }) if id == reservation_id && reservation_kind == kind => {}
            _ => {
                return Err(CacheError::InvariantViolation(
                    "pre_write finalize reservation mismatch",
                ));
            }
        }
        let removed = self.entries.remove(&block_index);
        debug_assert!(removed.is_some());
        Ok(())
    }
}
