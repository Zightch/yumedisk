use std::collections::BTreeMap;

use crate::appkernel;
use crate::error::BackendError;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct StagedFragment {
    pub seq: u32,
    pub disk_offset_bytes: u64,
    pub ordinal: u64,
    pub data: Vec<u8>,
}

#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct StagedWriteRecord {
    pub total_seq: u32,
    pub fragments: BTreeMap<u32, StagedFragment>,
}

#[derive(Debug, Default)]
pub struct StagingStore {
    writes: BTreeMap<u64, StagedWriteRecord>,
    next_ordinal: u64,
}

impl StagingStore {
    pub fn new() -> Self {
        Self {
            writes: BTreeMap::new(),
            next_ordinal: 1,
        }
    }

    pub fn stage_write_locked(
        &mut self,
        op: &appkernel::AkWriteOp,
        data_buffer: &[u8],
        disk_size_bytes: u64,
    ) -> appkernel::AkStatus {
        if data_buffer.len() != op.data_length as usize {
            return appkernel::AK_STATUS_INVALID_PARAMETER;
        }

        let write_begin = op.offset_bytes;
        let write_end = write_begin.saturating_add(u64::from(op.data_length));
        if write_end < write_begin || write_end > disk_size_bytes {
            return appkernel::AK_STATUS_INVALID_PARAMETER;
        }

        let record = self.writes.entry(op.event_id).or_default();
        if record.total_seq != 0 && record.total_seq != op.total_seq {
            return appkernel::AK_STATUS_INVALID_PARAMETER;
        }

        record.total_seq = op.total_seq;
        let fragment = StagedFragment {
            seq: op.seq,
            disk_offset_bytes: op.offset_bytes,
            ordinal: self.next_ordinal,
            data: data_buffer.to_vec(),
        };
        self.next_ordinal += 1;
        record.fragments.insert(op.seq, fragment);
        appkernel::AK_STATUS_SUCCESS
    }

    /// Whether any staged fragment covers a byte of `[request_begin,
    /// request_begin + length)`. A read that misses staging entirely can be
    /// served straight from media; one that touches it must go through
    /// `overlay_read_locked` so the not-yet-committed bytes win.
    pub fn overlaps_locked(&self, request_begin: u64, length: usize) -> bool {
        if length == 0 || self.writes.is_empty() {
            return false;
        }

        let request_end = request_begin.saturating_add(length as u64);
        self.writes.values().any(|entry| {
            entry.fragments.values().any(|fragment| {
                let fragment_begin = fragment.disk_offset_bytes;
                let fragment_end = fragment_begin.saturating_add(fragment.data.len() as u64);
                fragment_end > request_begin && fragment_begin < request_end
            })
        })
    }

    pub fn overlay_read_locked(&self, request_begin: u64, buffer: &mut [u8]) {
        #[derive(Clone, Copy)]
        struct OverlaySlice<'a> {
            ordinal: u64,
            dest_offset: usize,
            source_offset: usize,
            length: usize,
            data: &'a [u8],
        }

        if buffer.is_empty() || self.writes.is_empty() {
            return;
        }

        let request_end = request_begin.saturating_add(buffer.len() as u64);
        let mut overlays = Vec::new();

        for staged_entry in self.writes.values() {
            for fragment in staged_entry.fragments.values() {
                let fragment_begin = fragment.disk_offset_bytes;
                let fragment_end = fragment_begin.saturating_add(fragment.data.len() as u64);
                if fragment_end <= request_begin || fragment_begin >= request_end {
                    continue;
                }

                let overlap_begin = fragment_begin.max(request_begin);
                let overlap_end = fragment_end.min(request_end);
                if overlap_end <= overlap_begin {
                    continue;
                }

                overlays.push(OverlaySlice {
                    ordinal: fragment.ordinal,
                    dest_offset: (overlap_begin - request_begin) as usize,
                    source_offset: (overlap_begin - fragment_begin) as usize,
                    length: (overlap_end - overlap_begin) as usize,
                    data: &fragment.data,
                });
            }
        }

        overlays.sort_by_key(|slice| slice.ordinal);

        if overlays.is_empty() {
            return;
        }

        for slice in overlays {
            let end = slice.dest_offset + slice.length;
            let source_end = slice.source_offset + slice.length;
            buffer[slice.dest_offset..end]
                .copy_from_slice(&slice.data[slice.source_offset..source_end]);
        }
    }

    pub fn commit_locked<F>(
        &mut self,
        event_id: u64,
        disk_size_bytes: u64,
        mut write_range_fn: F,
    ) -> bool
    where
        F: FnMut(u64, &[u8]) -> Result<(), BackendError>,
    {
        /* 直接取走整条记录的所有权，让每个 fragment 的数据块跟着所有权进到媒体写，
           不再为了提交而整条克隆一次。失败时把记录放回原位，保持和改动前一致的
           语义：提交失败的写仍然留在 store 里，后续 overlay 读依旧能看到它。 */
        let Some(record) = self.writes.remove(&event_id) else {
            return true;
        };

        let mut commit_ok = true;
        for fragment in record.fragments.values() {
            let end_offset = fragment
                .disk_offset_bytes
                .saturating_add(fragment.data.len() as u64);
            if end_offset < fragment.disk_offset_bytes || end_offset > disk_size_bytes {
                commit_ok = false;
                break;
            }

            if !fragment.data.is_empty()
                && write_range_fn(fragment.disk_offset_bytes, &fragment.data).is_err()
            {
                commit_ok = false;
                break;
            }
        }

        if !commit_ok {
            self.writes.insert(event_id, record);
            return false;
        }

        true
    }

    pub fn reject_locked(&mut self, event_id: u64) {
        self.writes.remove(&event_id);
    }

    pub fn clear_locked(&mut self) {
        self.writes.clear();
        self.next_ordinal = 1;
    }
}

#[cfg(test)]
mod tests {
    use super::StagingStore;
    use crate::appkernel;
    use crate::error::BackendError;

    const DISK_SIZE_BYTES: u64 = 1024u64 * 1024u64;

    fn write_op(
        event_id: u64,
        seq: u32,
        total_seq: u32,
        offset_bytes: u64,
        data_length: u32,
    ) -> appkernel::AkWriteOp {
        appkernel::AkWriteOp {
            target_id: 0,
            disk_runtime_id: 1,
            event_id,
            seq,
            total_seq,
            lba: offset_bytes / 512u64,
            offset_bytes,
            byte_offset_in_write: 0,
            data_length,
            flags: 0,
        }
    }

    #[test]
    fn overlay_read_on_empty_store_keeps_the_buffer_untouched() {
        let store = StagingStore::new();
        let mut buffer = [0x5Au8; 8];

        store.overlay_read_locked(0, &mut buffer);

        assert_eq!(buffer, [0x5Au8; 8]);
    }

    #[test]
    fn commit_writes_every_fragment_then_drops_the_record() {
        let mut store = StagingStore::new();
        assert_eq!(
            store.stage_write_locked(&write_op(7, 0, 2, 4096, 4), &[1, 2, 3, 4], DISK_SIZE_BYTES),
            appkernel::AK_STATUS_SUCCESS
        );
        assert_eq!(
            store.stage_write_locked(
                &write_op(7, 1, 2, 8192, 2),
                &[9, 9],
                DISK_SIZE_BYTES
            ),
            appkernel::AK_STATUS_SUCCESS
        );

        let mut written: Vec<(u64, Vec<u8>)> = Vec::new();
        let committed = store.commit_locked(7, DISK_SIZE_BYTES, |offset, data| {
            written.push((offset, data.to_vec()));
            Ok(())
        });

        assert!(committed);
        assert_eq!(written, vec![(4096u64, vec![1u8, 2, 3, 4]), (8192u64, vec![9u8, 9])]);

        let mut buffer = [0u8; 4];
        store.overlay_read_locked(4096, &mut buffer);
        assert_eq!(buffer, [0u8; 4]);
    }

    #[test]
    fn commit_failure_keeps_the_record_for_later_overlay_reads() {
        let mut store = StagingStore::new();
        assert_eq!(
            store.stage_write_locked(&write_op(3, 0, 1, 512, 2), &[7, 7], DISK_SIZE_BYTES),
            appkernel::AK_STATUS_SUCCESS
        );

        let committed = store.commit_locked(3, DISK_SIZE_BYTES, |_offset, _data| {
            Err(BackendError::InvalidMediaInstance)
        });

        assert!(!committed);

        let mut buffer = [0u8; 2];
        store.overlay_read_locked(512, &mut buffer);
        assert_eq!(buffer, [7u8, 7]);
    }

    #[test]
    fn stage_write_rejects_a_range_that_leaves_the_disk() {
        let mut store = StagingStore::new();

        assert_eq!(
            store.stage_write_locked(
                &write_op(5, 0, 1, DISK_SIZE_BYTES - 2u64, 4),
                &[1, 2, 3, 4],
                DISK_SIZE_BYTES
            ),
            appkernel::AK_STATUS_INVALID_PARAMETER
        );

        let mut buffer = [0u8; 2];
        store.overlay_read_locked(DISK_SIZE_BYTES - 2u64, &mut buffer);
        assert_eq!(buffer, [0u8; 2]);
    }

    #[test]
    fn overlay_read_applies_the_newest_write_last() {
        let mut store = StagingStore::new();
        assert_eq!(
            store.stage_write_locked(&write_op(1, 0, 1, 0, 4), &[1, 1, 1, 1], DISK_SIZE_BYTES),
            appkernel::AK_STATUS_SUCCESS
        );
        assert_eq!(
            store.stage_write_locked(&write_op(2, 0, 1, 1, 2), &[2, 2], DISK_SIZE_BYTES),
            appkernel::AK_STATUS_SUCCESS
        );

        let mut buffer = [0u8; 4];
        store.overlay_read_locked(0, &mut buffer);

        assert_eq!(buffer, [1u8, 2, 2, 1]);
    }

    #[test]
    fn overlap_covers_only_the_ranges_staging_actually_touches() {
        let mut store = StagingStore::new();
        assert!(!store.overlaps_locked(0, 4096));

        assert_eq!(
            store.stage_write_locked(&write_op(4, 0, 1, 1024, 512), &[3u8; 512], DISK_SIZE_BYTES),
            appkernel::AK_STATUS_SUCCESS
        );

        assert!(store.overlaps_locked(0, 4096));
        assert!(store.overlaps_locked(1024, 1));
        assert!(store.overlaps_locked(1023, 2));
        assert!(!store.overlaps_locked(0, 1024));
        assert!(!store.overlaps_locked(1536, 4096));
        assert!(!store.overlaps_locked(0, 0));
    }

    #[test]
    fn commit_of_an_unknown_event_succeeds_without_writing() {
        let mut store = StagingStore::new();
        let mut write_count = 0u32;

        let committed = store.commit_locked(99, DISK_SIZE_BYTES, |_offset, _data| {
            write_count += 1u32;
            Ok(())
        });

        assert!(committed);
        assert_eq!(write_count, 0u32);
    }
}
