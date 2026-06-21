use std::ops::Range;
use std::time::Instant;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum PreWriteDrainCause {
    FullPromote,
    ForegroundCapacityPressure,
    WorkerExpired,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum PreWriteLifecycle {
    OpenPartial,
    FullPendingPromote,
    ReservedForReadMaterialize,
    ReservedForTempDrain,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum PreWriteReservationKind {
    ReadMaterialize,
    TempDrain { cause: PreWriteDrainCause },
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct PreWriteReservation {
    pub(crate) block_index: u64,
    pub(crate) reservation_id: u64,
    pub(crate) kind: PreWriteReservationKind,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct PreWriteSnapshot {
    pub(crate) block_index: u64,
    pub(crate) valid_len: usize,
    pub(crate) first_write_at: Instant,
    pub(crate) lifecycle: PreWriteLifecycle,
    pub(crate) covered_ranges: Vec<Range<usize>>,
    pub(crate) data: Vec<u8>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct PreWriteLookup {
    pub(crate) lifecycle: PreWriteLifecycle,
    pub(crate) valid_len: usize,
    pub(crate) is_full_block: bool,
    pub(crate) first_write_at: Instant,
    pub(crate) has_reservation: bool,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct PreWriteEntry {
    pub(crate) valid_len: usize,
    pub(crate) first_write_at: Instant,
    pub(crate) last_update_at: Instant,
    pub(crate) lifecycle: PreWriteLifecycle,
    pub(crate) covered_ranges: Vec<Range<usize>>,
    pub(crate) data: Box<[u8]>,
    pub(crate) active_reservation: Option<PreWriteReservation>,
}

impl PreWriteEntry {
    pub(crate) fn new(block_size: usize, valid_len: usize, now: Instant) -> Self {
        Self {
            valid_len,
            first_write_at: now,
            last_update_at: now,
            lifecycle: PreWriteLifecycle::OpenPartial,
            covered_ranges: Vec::new(),
            data: vec![0; block_size].into_boxed_slice(),
            active_reservation: None,
        }
    }

    pub(crate) fn is_full_block(&self, block_size: usize) -> bool {
        self.covered_ranges.len() == 1
            && self.covered_ranges[0].start == 0
            && self.covered_ranges[0].end == block_size
    }

    pub(crate) fn lookup(&self, block_size: usize) -> PreWriteLookup {
        PreWriteLookup {
            lifecycle: self.lifecycle,
            valid_len: self.valid_len,
            is_full_block: self.is_full_block(block_size),
            first_write_at: self.first_write_at,
            has_reservation: self.active_reservation.is_some(),
        }
    }

    pub(crate) fn snapshot(&self, block_index: u64) -> PreWriteSnapshot {
        PreWriteSnapshot {
            block_index,
            valid_len: self.valid_len,
            first_write_at: self.first_write_at,
            lifecycle: self.lifecycle,
            covered_ranges: self.covered_ranges.clone(),
            data: self.data.to_vec(),
        }
    }
}
