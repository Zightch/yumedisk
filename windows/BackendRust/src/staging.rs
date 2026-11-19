use std::collections::BTreeMap;

use crate::appkernel;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct StagedFragment {
    pub seq: u32,
    pub disk_offset_bytes: u64,
    pub ordinal: u64,
    /// The whole write-slot buffer the miniport filled. Staging keeps the
    /// buffer rather than copying the payload out of it, and `payload()` is the
    /// part that belongs to this write.
    pub buffer: Vec<u8>,
    pub payload_offset: usize,
    pub payload_length: usize,
}

impl StagedFragment {
    pub fn payload(&self) -> &[u8] {
        &self.buffer[self.payload_offset..self.payload_offset + self.payload_length]
    }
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

    /// `buffer` is the whole write-slot allocation the miniport filled, which
    /// staging takes ownership of instead of copying the payload out of it. The
    /// caller hands the buffer back through the returned `Err` when the write
    /// is rejected, so AppKernel can keep using it.
    pub fn stage_write_locked(
        &mut self,
        op: &appkernel::AkWriteOp,
        buffer: Vec<u8>,
        payload_offset: usize,
        payload_length: usize,
        disk_size_bytes: u64,
    ) -> Result<(), (appkernel::AkStatus, Vec<u8>)> {
        match payload_offset.checked_add(payload_length) {
            Some(end) if payload_length == op.data_length as usize && end <= buffer.len() => {}
            _ => return Err((appkernel::AK_STATUS_INVALID_PARAMETER, buffer)),
        }

        let write_begin = op.offset_bytes;
        let write_end = write_begin.saturating_add(u64::from(op.data_length));
        if write_end < write_begin || write_end > disk_size_bytes {
            return Err((appkernel::AK_STATUS_INVALID_PARAMETER, buffer));
        }

        let record = self.writes.entry(op.event_id).or_default();
        if record.total_seq != 0 && record.total_seq != op.total_seq {
            return Err((appkernel::AK_STATUS_INVALID_PARAMETER, buffer));
        }

        record.total_seq = op.total_seq;
        let fragment = StagedFragment {
            seq: op.seq,
            disk_offset_bytes: op.offset_bytes,
            ordinal: self.next_ordinal,
            buffer,
            payload_offset,
            payload_length,
        };
        self.next_ordinal += 1;
        record.fragments.insert(op.seq, fragment);
        Ok(())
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
                let fragment_end = fragment_begin.saturating_add(fragment.payload_length as u64);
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
                let fragment_end = fragment_begin.saturating_add(fragment.payload_length as u64);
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
                    data: fragment.payload(),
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

    /// Takes the whole record out of the store. The caller copies its fragments
    /// into media outside the disk runtime lock, then calls `put_record_locked`
    /// back only if that copy failed: a failed commit keeps the record so later
    /// overlay reads still see the not-yet-committed bytes.
    pub fn take_record_locked(&mut self, event_id: u64) -> Option<StagedWriteRecord> {
        self.writes.remove(&event_id)
    }

    /// 弹出接管：按提交顺序（event id 升序）把所有记录移出 staging。
    /// 接管失败时用 `restore_all_locked` 原样放回，数据不丢。
    pub fn take_all_locked(&mut self) -> Vec<(u64, StagedWriteRecord)> {
        std::mem::take(&mut self.writes).into_iter().collect()
    }

    pub fn restore_all_locked(&mut self, records: Vec<(u64, StagedWriteRecord)>) {
        for (event_id, record) in records {
            self.writes.insert(event_id, record);
        }
    }

    pub fn put_record_locked(&mut self, event_id: u64, record: StagedWriteRecord) {
        self.writes.insert(event_id, record);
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

    /// Stages `payload` as the whole slot buffer, which is how the host hands
    /// it over when the payload starts at offset 0.
    fn stage(
        store: &mut StagingStore,
        op: &appkernel::AkWriteOp,
        payload: Vec<u8>,
    ) -> appkernel::AkStatus {
        let payload_length = payload.len();
        match store.stage_write_locked(op, payload, 0, payload_length, DISK_SIZE_BYTES) {
            Ok(()) => appkernel::AK_STATUS_SUCCESS,
            Err((status, _)) => status,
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
    fn taken_record_hands_every_fragment_to_the_caller() {
        let mut store = StagingStore::new();
        assert_eq!(
            stage(&mut store, &write_op(7, 0, 2, 4096, 4), vec![1, 2, 3, 4]),
            appkernel::AK_STATUS_SUCCESS
        );
        assert_eq!(
            stage(&mut store, &write_op(7, 1, 2, 8192, 2), vec![9, 9]),
            appkernel::AK_STATUS_SUCCESS
        );

        let record = store
            .take_record_locked(7)
            .expect("the staged record should be handed out");
        let written: Vec<(u64, Vec<u8>)> = record
            .fragments
            .values()
            .map(|fragment| (fragment.disk_offset_bytes, fragment.payload().to_vec()))
            .collect();

        assert_eq!(written, vec![(4096u64, vec![1u8, 2, 3, 4]), (8192u64, vec![9u8, 9])]);
        assert!(store.take_record_locked(7).is_none());

        let mut buffer = [0u8; 4];
        store.overlay_read_locked(4096, &mut buffer);
        assert_eq!(buffer, [0u8; 4]);
    }

    #[test]
    fn a_record_put_back_after_a_failed_commit_still_feeds_overlay_reads() {
        let mut store = StagingStore::new();
        assert_eq!(
            stage(&mut store, &write_op(3, 0, 1, 512, 2), vec![7, 7]),
            appkernel::AK_STATUS_SUCCESS
        );

        let record = store
            .take_record_locked(3)
            .expect("the staged record should be handed out");
        store.put_record_locked(3, record);

        let mut buffer = [0u8; 2];
        store.overlay_read_locked(512, &mut buffer);
        assert_eq!(buffer, [7u8, 7]);
    }

    #[test]
    fn stage_write_rejects_a_range_that_leaves_the_disk() {
        let mut store = StagingStore::new();

        assert_eq!(
            stage(
                &mut store,
                &write_op(5, 0, 1, DISK_SIZE_BYTES - 2u64, 4),
                vec![1, 2, 3, 4]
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
            stage(&mut store, &write_op(1, 0, 1, 0, 4), vec![1, 1, 1, 1]),
            appkernel::AK_STATUS_SUCCESS
        );
        assert_eq!(
            stage(&mut store, &write_op(2, 0, 1, 1, 2), vec![2, 2]),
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
            stage(&mut store, &write_op(4, 0, 1, 1024, 512), vec![3u8; 512]),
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
    fn taking_an_unknown_event_yields_nothing() {
        let mut store = StagingStore::new();

        assert!(store.take_record_locked(99).is_none());
    }

    #[test]
    fn take_all_returns_records_in_event_order_and_restore_puts_them_back() {
        let mut store = StagingStore::new();

        assert_eq!(
            stage(&mut store, &write_op(2, 0, 1, 0, 4), vec![2u8; 4]),
            appkernel::AK_STATUS_SUCCESS
        );
        assert_eq!(
            stage(&mut store, &write_op(1, 0, 1, 8, 4), vec![1u8; 4]),
            appkernel::AK_STATUS_SUCCESS
        );

        let records = store.take_all_locked();
        let ids: Vec<u64> = records.iter().map(|(event_id, _)| *event_id).collect();
        assert_eq!(ids, [1u64, 2]);
        assert!(!store.overlaps_locked(0, 16));

        store.restore_all_locked(records);
        assert!(store.overlaps_locked(0, 4));
        assert!(store.overlaps_locked(8, 4));
        assert_eq!(store.take_record_locked(1).expect("record 1").total_seq, 1);
        assert_eq!(store.take_record_locked(2).expect("record 2").total_seq, 1);
    }
}
