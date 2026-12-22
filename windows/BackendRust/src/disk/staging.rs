//! Per-disk staged write records and the read overlay.

use std::collections::BTreeMap;
use std::sync::Arc;

use crate::types::{STAGING_BACKLOG_MAX, STAGING_BACKLOG_MIN, STAGING_BACKLOG_QUEUE_FACTOR};

#[derive(Clone, Copy)]
pub(super) enum Scope {
    Event(u64),
    All,
}

impl Scope {
    fn includes(self, record: &StagedRecord) -> bool {
        match self {
            Self::Event(id) => record.event_id == id,
            Self::All => true,
        }
    }
}

/// An owned acquisition from the write slot buffer pool.
///
/// The whole slot buffer is retained so the callback ownership contract is
/// preserved; payload reads use the fragment slice inside it.
pub(crate) struct SlotData {
    slot: Box<[u8]>,
    payload_offset: usize,
    payload_len: usize,
}

impl SlotData {
    pub(crate) fn new(slot: Box<[u8]>, payload_offset: usize, payload_len: usize) -> Self {
        Self {
            slot,
            payload_offset,
            payload_len,
        }
    }

    pub(crate) fn payload(&self) -> &[u8] {
        &self.slot[self.payload_offset..self.payload_offset + self.payload_len]
    }

    fn len(&self) -> usize {
        self.payload_len
    }
}

pub(crate) struct StagedRecord {
    event_id: u64,
    seq: u32,
    total_seq: u32,
    pub(crate) offset_bytes: u64,
    pub(crate) data: Arc<SlotData>,
    committing: bool,
}

impl StagedRecord {
    fn end_offset(&self) -> u64 {
        self.offset_bytes + self.data.len() as u64
    }
}

/// Snapshot of one committing record handed to the commit worker.
pub(crate) struct CommitPiece {
    pub(crate) ordinal: u64,
    pub(crate) offset_bytes: u64,
    pub(crate) data: Arc<SlotData>,
}

pub(crate) struct StagingSet {
    limit: usize,
    backpressured: bool,
    records: BTreeMap<u64, StagedRecord>,
    next_ordinal: u64,
}

impl StagingSet {
    pub(super) fn new(queue_depth: u32) -> Self {
        Self {
            records: BTreeMap::new(),
            next_ordinal: 0,
            limit: backlog_limit(queue_depth),
            backpressured: false,
        }
    }

    fn refresh_pressure(&mut self) {
        let count = self.records.len();
        if count >= self.limit {
            self.backpressured = true;
        } else if count <= self.limit / 2 {
            self.backpressured = false;
        }
    }

    pub(super) fn backpressured(&self) -> bool {
        self.backpressured
    }

    // AK processes slots before Closed[] on the same worker. Only a job
    // already owned by the commit thread can make progress without that worker.
    pub(crate) fn has_commit(&self) -> bool {
        self.records.values().any(|record| record.committing)
    }

    pub(crate) fn insert(
        &mut self,
        event_id: u64,
        seq: u32,
        total_seq: u32,
        offset_bytes: u64,
        data: Arc<SlotData>,
    ) {
        let ordinal = self.next_ordinal;
        self.next_ordinal = self.next_ordinal.wrapping_add(1);
        let record = StagedRecord {
            event_id,
            seq,
            total_seq,
            offset_bytes,
            data,
            committing: false,
        };
        self.records.insert(ordinal, record);
        self.refresh_pressure();
    }

    pub(crate) fn pending_fragments(&self) -> usize {
        self.records.len()
    }

    /// Check that a new fragment agrees with the event's existing `TotalSeq`
    /// and that this `Seq` has not been staged yet.
    pub(crate) fn validate_stage(&self, event_id: u64, seq: u32, total_seq: u32) -> bool {
        self.records
            .values()
            .filter(|record| record.event_id == event_id)
            .all(|record| record.total_seq == total_seq && record.seq != seq)
    }

    pub(crate) fn overlaps(&self, offset: u64, length: u64) -> bool {
        if length == 0 {
            return false;
        }
        let end = offset.saturating_add(length);
        self.records
            .values()
            .any(|record| record.offset_bytes < end && record.end_offset() > offset)
    }

    pub(crate) fn overlay_read(&self, offset: u64, out: &mut [u8]) {
        let request_end = offset + out.len() as u64;
        for record in self.records.values() {
            let start = record.offset_bytes.max(offset);
            let end = record.end_offset().min(request_end);
            if start >= end {
                continue;
            }
            let dst_start = (start - offset) as usize;
            let src_start = (start - record.offset_bytes) as usize;
            let length = (end - start) as usize;
            let payload = record.data.payload();
            out[dst_start..dst_start + length]
                .copy_from_slice(&payload[src_start..src_start + length]);
        }
    }

    pub(super) fn mark(&mut self, scope: Scope, committing: bool) -> bool {
        let mut found = false;
        for record in self.records.values_mut().filter(|r| scope.includes(r)) {
            record.committing = committing;
            found = true;
        }
        found
    }

    pub(super) fn pieces(&self, scope: Scope) -> impl Iterator<Item = CommitPiece> + '_ {
        self.records
            .iter()
            .filter(move |(_, r)| r.committing && scope.includes(r))
            .map(|(&ordinal, r)| CommitPiece {
                ordinal,
                offset_bytes: r.offset_bytes,
                data: Arc::clone(&r.data),
            })
    }

    pub(super) fn finish(&mut self, ordinal: u64) {
        self.records.remove(&ordinal);
        self.refresh_pressure();
    }

    pub(super) fn reject_event(&mut self, event_id: u64) {
        self.records.retain(|_, r| r.event_id != event_id);
        self.refresh_pressure();
    }

    pub(super) fn take_all(&mut self) -> BTreeMap<u64, StagedRecord> {
        let records = std::mem::take(&mut self.records);
        self.refresh_pressure();
        records
    }

    pub(super) fn restore_all(&mut self, records: BTreeMap<u64, StagedRecord>) {
        debug_assert!(self.records.is_empty());
        self.records = records;
        self.mark(Scope::All, false);
        self.refresh_pressure();
    }
}

pub(crate) fn backlog_limit(queue_depth: u32) -> usize {
    (queue_depth as usize)
        .saturating_mul(STAGING_BACKLOG_QUEUE_FACTOR)
        .clamp(STAGING_BACKLOG_MIN, STAGING_BACKLOG_MAX)
}
