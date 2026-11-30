use std::collections::HashSet;
use std::ops::Range;
use std::sync::Arc;

/// 一段已接收、尚未写成远端写请求的脏数据。
///
/// `data` 用 `Arc<[u8]>` 保存，提交给 send worker 时只克隆句柄，不再复制字节。
#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct FlushRange {
    pub(crate) start: u64,
    pub(crate) data: Arc<[u8]>,
}

impl FlushRange {
    fn new(start: u64, data: Arc<[u8]>) -> Self {
        Self { start, data }
    }

    pub(crate) fn end(&self) -> u64 {
        self.start + self.data.len() as u64
    }

    pub(crate) fn len(&self) -> usize {
        self.data.len()
    }

    fn overlaps(&self, start: u64, end: u64) -> bool {
        self.start < end && start < self.end()
    }
}

/// flush 层的范围队列。
///
/// - `pending`：已接收、未写远端的脏范围，按 `start` 升序且互不重叠；
/// - `inflight`：已经交给 send worker、正在写远端的范围，同一批内互不重叠。
///
/// 两个集合之间也不允许重叠：提交与 `inflight` 重叠时由调用方阻塞等待。
#[derive(Debug, Default)]
pub(crate) struct FlushState {
    pending: Vec<FlushRange>,
    inflight: Vec<FlushRange>,
}

impl FlushState {
    pub(crate) fn is_idle(&self) -> bool {
        self.pending.is_empty() && self.inflight.is_empty()
    }

    pub(crate) fn pending_range_count(&self) -> usize {
        self.pending.len()
    }

    pub(crate) fn inflight_range_count(&self) -> usize {
        self.inflight.len()
    }

    pub(crate) fn pending_bytes(&self) -> usize {
        self.pending.iter().map(FlushRange::len).sum()
    }

    pub(crate) fn inflight_bytes(&self) -> usize {
        self.inflight.iter().map(FlushRange::len).sum()
    }

    pub(crate) fn overlaps_inflight(&self, start: u64, end: u64) -> bool {
        self.inflight.iter().any(|range| range.overlaps(start, end))
    }

    /// 范围是否被 pending 或 inflight 覆盖；用于读路径和 large read 旁路判断。
    pub(crate) fn has_overlap(&self, start: u64, end: u64) -> bool {
        self.pending.iter().any(|range| range.overlaps(start, end))
            || self.overlaps_inflight(start, end)
    }

    /// 某个块是否被 flush 层覆盖；块内任意字节命中即算覆盖。
    pub(crate) fn block_has_data(&self, block_base: u64, block_len: usize) -> bool {
        self.has_overlap(block_base, block_base + block_len as u64)
    }

    pub(crate) fn covered_blocks(&self, block_size: u64) -> HashSet<u64> {
        let mut blocks = HashSet::new();
        for range in self.pending.iter().chain(self.inflight.iter()) {
            let first = range.start / block_size;
            let last = (range.end() - 1) / block_size;
            for block_index in first..=last {
                blocks.insert(block_index);
            }
        }
        blocks
    }

    /// 把一段脏数据并入 pending，后提交的字节覆盖先提交的字节。
    pub(crate) fn submit(&mut self, start: u64, data: &[u8]) {
        if data.is_empty() {
            return;
        }

        let new_end = start + data.len() as u64;
        let mut first_affected = self.pending.len();
        for (index, range) in self.pending.iter().enumerate() {
            if range.end() >= start {
                first_affected = index;
                break;
            }
        }

        let mut merge_start = start;
        let mut merge_end = new_end;
        let mut last_affected = first_affected;
        while last_affected < self.pending.len() {
            let range = &self.pending[last_affected];
            if range.start > merge_end {
                break;
            }
            merge_start = merge_start.min(range.start);
            merge_end = merge_end.max(range.end());
            last_affected += 1;
        }

        if first_affected == last_affected {
            let range = FlushRange::new(start, Arc::from(data));
            let index = self
                .pending
                .partition_point(|existing| existing.start < start);
            self.pending.insert(index, range);
            return;
        }

        let span = usize::try_from(merge_end - merge_start).expect("flush merge span fits usize");
        let mut merged = vec![0u8; span];
        for range in &self.pending[first_affected..last_affected] {
            let offset = usize::try_from(range.start - merge_start).expect("flush range offset");
            merged[offset..offset + range.len()].copy_from_slice(&range.data);
        }
        let new_offset = usize::try_from(start - merge_start).expect("flush submit offset");
        merged[new_offset..new_offset + data.len()].copy_from_slice(data);
        self.pending.splice(
            first_affected..last_affected,
            [FlushRange::new(merge_start, Arc::from(merged))],
        );
    }

    /// 把一个块缓冲区内被 flush 覆盖的字节覆盖到 `target`，返回仍需读远端的缺口。
    ///
    /// 缺口以绝对偏移返回，调用方按缺口读远端即可。
    pub(crate) fn overlay_block(
        &self,
        block_base: u64,
        target: &mut [u8],
    ) -> Result<Vec<Range<u64>>, crate::CacheError> {
        let block_end = block_base.checked_add(target.len() as u64).ok_or(
            crate::CacheError::ArithmeticOverflow("flush overlay block end"),
        )?;
        let mut covered = vec![false; target.len()];

        // inflight 是更早的提交，pending 是更新的提交；两者不重叠，先写 inflight。
        for range in self.inflight.iter().chain(self.pending.iter()) {
            if !range.overlaps(block_base, block_end) {
                continue;
            }
            let copy_start = range.start.max(block_base);
            let copy_end = range.end().min(block_end);
            let target_offset = usize::try_from(copy_start - block_base)
                .map_err(|_| crate::CacheError::ArithmeticOverflow("flush overlay offset"))?;
            let source_offset = usize::try_from(copy_start - range.start)
                .map_err(|_| crate::CacheError::ArithmeticOverflow("flush overlay source"))?;
            let length = usize::try_from(copy_end - copy_start)
                .map_err(|_| crate::CacheError::ArithmeticOverflow("flush overlay length"))?;
            target[target_offset..target_offset + length]
                .copy_from_slice(&range.data[source_offset..source_offset + length]);
            covered[target_offset..target_offset + length].fill(true);
        }

        let mut gaps = Vec::new();
        let mut index = 0usize;
        while index < covered.len() {
            if covered[index] {
                index += 1;
                continue;
            }
            let gap_start = index;
            while index < covered.len() && !covered[index] {
                index += 1;
            }
            gaps.push(block_base + gap_start as u64..block_base + index as u64);
        }
        Ok(gaps)
    }

    /// 把当前 pending 整批移入 inflight，返回值供 send worker 使用。
    pub(crate) fn take_batch(&mut self) -> Vec<FlushRange> {
        debug_assert!(self.inflight.is_empty());
        let batch = std::mem::take(&mut self.pending);
        self.inflight.extend(batch.iter().cloned());
        batch
    }

    /// 远端写成功后只清除本批 inflight 中的这一段。
    pub(crate) fn ack(&mut self, start: u64, len: usize) {
        let end = start + len as u64;
        let before = self.inflight.len();
        self.inflight
            .retain(|range| !(range.start == start && range.end() == end));
        debug_assert_eq!(self.inflight.len() + 1, before, "flush ack range missing");
    }

    /// 远端写失败时把这一段退回 pending，等待下一轮重试。
    pub(crate) fn requeue(&mut self, start: u64, len: usize) {
        let end = start + len as u64;
        let position = self
            .inflight
            .iter()
            .position(|range| range.start == start && range.end() == end);
        let Some(position) = position else {
            debug_assert!(false, "flush requeue range missing");
            return;
        };
        let range = self.inflight.remove(position);
        let data = range.data.to_vec();
        self.submit(start, &data);
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub(crate) fn debug_ranges(&self) -> Vec<crate::test_support::FlushRangeSnapshot> {
        self.pending
            .iter()
            .map(|range| crate::test_support::FlushRangeSnapshot {
                start: range.start,
                len: range.len(),
                inflight: false,
            })
            .chain(
                self.inflight
                    .iter()
                    .map(|range| crate::test_support::FlushRangeSnapshot {
                        start: range.start,
                        len: range.len(),
                        inflight: true,
                    }),
            )
            .collect()
    }
}

#[cfg(test)]
mod tests {
    use super::FlushState;

    #[test]
    fn submit_merges_adjacent_ranges() {
        let mut flush = FlushState::default();
        flush.submit(0, &[1, 2]);
        flush.submit(2, &[3, 4]);

        assert_eq!(flush.pending_range_count(), 1);
        assert_eq!(&*flush.pending[0].data, &[1, 2, 3, 4]);
    }

    #[test]
    fn later_submit_overwrites_pending_bytes() {
        let mut flush = FlushState::default();
        flush.submit(0, &[1, 2, 3, 4]);
        flush.submit(1, &[9, 9]);

        assert_eq!(flush.pending_range_count(), 1);
        assert_eq!(&*flush.pending[0].data, &[1, 9, 9, 4]);
    }

    #[test]
    fn submit_keeps_disjoint_ranges_sorted() {
        let mut flush = FlushState::default();
        flush.submit(10, &[1]);
        flush.submit(0, &[2]);

        assert_eq!(flush.pending_range_count(), 2);
        assert_eq!(flush.pending[0].start, 0);
        assert_eq!(flush.pending[1].start, 10);
    }

    #[test]
    fn overlay_reports_missing_gaps() {
        let mut flush = FlushState::default();
        flush.submit(100, &[7, 8]);
        let mut block = [0u8; 16];

        let gaps = flush.overlay_block(96, &mut block).unwrap();

        assert_eq!(&block[4..6], &[7, 8]);
        assert_eq!(gaps, vec![96..100, 102..112]);
    }

    #[test]
    fn inflight_ranges_block_submission_and_serve_reads() {
        let mut flush = FlushState::default();
        flush.submit(0, &[1, 2, 3, 4]);
        let batch = flush.take_batch();
        assert_eq!(batch.len(), 1);
        assert!(flush.overlaps_inflight(3, 2));
        assert!(!flush.overlaps_inflight(4, 1));

        let mut block = [0u8; 4];
        let gaps = flush.overlay_block(0, &mut block).unwrap();
        assert!(gaps.is_empty());
        assert_eq!(&block, &[1, 2, 3, 4]);

        flush.ack(0, 4);
        assert!(flush.is_idle());
    }

    #[test]
    fn requeue_returns_failed_range_to_pending() {
        let mut flush = FlushState::default();
        flush.submit(8, &[5]);
        let batch = flush.take_batch();
        assert_eq!(batch.len(), 1);

        flush.requeue(8, 1);

        assert!(flush.is_idle() == false);
        assert_eq!(flush.pending_range_count(), 1);
        assert_eq!(flush.inflight_range_count(), 0);
        assert_eq!(&*flush.pending[0].data, &[5]);
    }
}
