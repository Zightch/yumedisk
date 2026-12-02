use std::collections::HashSet;
use std::ops::Range;
use std::sync::Arc;
use std::time::{Duration, Instant};

/// 一次提交的派发策略。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum FlushPolicy {
    /// 立即可派发：整块覆盖写、large write 旁路。
    Immediate,
    /// 在 TTL 窗口内等待后续提交合并，`due_at = now + ttl`。
    Hold { ttl: Duration },
}

/// 一段已接收、尚未写成远端写请求的脏数据。
///
/// `data` 用 `Arc<[u8]>` 保存，提交给 send worker 时只克隆句柄，不再复制字节。
#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct FlushRange {
    pub(crate) start: u64,
    pub(crate) data: Arc<[u8]>,
    /// 最早允许派发的时刻；合并时取范围内最早值，后写不延长。
    pub(crate) due_at: Instant,
    /// 第一次提交的时刻；诊断用它算最老 pending 年龄。
    pub(crate) first_seen: Instant,
    /// 提交顺序；合并后取最大值，覆盖时按它从小到大写入。
    pub(crate) submit_seq: u64,
}

impl FlushRange {
    fn new(
        start: u64,
        data: Arc<[u8]>,
        due_at: Instant,
        first_seen: Instant,
        submit_seq: u64,
    ) -> Self {
        Self {
            start,
            data,
            due_at,
            first_seen,
            submit_seq,
        }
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
/// - `pending`：已接收、未写远端的脏范围，按 `start` 升序、互不重叠且互不相邻；
/// - `inflight`：已经交给 send worker、正在写远端的范围，同一批内互不重叠。
///
/// 两个集合之间也不允许重叠：提交与 `inflight` 重叠时由调用方阻塞等待。
#[derive(Debug, Default)]
pub(crate) struct FlushState {
    pending: Vec<FlushRange>,
    inflight: Vec<FlushRange>,
    pending_bytes: usize,
    next_submit_seq: u64,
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
        self.pending_bytes
    }

    pub(crate) fn inflight_bytes(&self) -> usize {
        self.inflight.iter().map(FlushRange::len).sum()
    }

    /// 最老 pending 范围已经等了多久；用于诊断。
    pub(crate) fn oldest_pending_age(&self, now: Instant) -> Duration {
        self.pending
            .iter()
            .map(|range| now.saturating_duration_since(range.first_seen))
            .max()
            .unwrap_or_default()
    }

    /// 已经到 TTL、可以派发的 pending 范围数；用于诊断。
    pub(crate) fn due_range_count(&self, now: Instant) -> usize {
        self.pending
            .iter()
            .filter(|range| range.due_at <= now)
            .count()
    }

    /// 距离下一个范围到期还有多久；`None` 表示 pending 为空。
    pub(crate) fn next_due_in(&self, now: Instant) -> Option<Duration> {
        self.pending
            .iter()
            .map(|range| range.due_at.saturating_duration_since(now))
            .min()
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
    pub(crate) fn submit(&mut self, start: u64, data: &[u8], policy: FlushPolicy, now: Instant) {
        if data.is_empty() {
            return;
        }

        let due_at = match policy {
            FlushPolicy::Immediate => now,
            FlushPolicy::Hold { ttl } => now.checked_add(ttl).unwrap_or(now),
        };
        let submit_seq = self.next_submit_seq;
        self.next_submit_seq += 1;
        self.insert_range(FlushRange::new(
            start,
            Arc::from(data),
            due_at,
            now,
            submit_seq,
        ));
    }

    /// 插入一个范围并按需合并；供 `submit` 和失败重试 `requeue` 共用。
    fn insert_range(&mut self, range: FlushRange) {
        let new_end = range.end();
        let mut first_affected = self.pending.len();
        for (index, existing) in self.pending.iter().enumerate() {
            if existing.end() >= range.start {
                first_affected = index;
                break;
            }
        }

        let mut merge_start = range.start;
        let mut merge_end = new_end;
        let mut last_affected = first_affected;
        while last_affected < self.pending.len() {
            let existing = &self.pending[last_affected];
            if existing.start > merge_end {
                break;
            }
            merge_start = merge_start.min(existing.start);
            merge_end = merge_end.max(existing.end());
            last_affected += 1;
        }

        if first_affected == last_affected {
            let index = self
                .pending
                .partition_point(|existing| existing.start < range.start);
            self.pending_bytes += range.len();
            self.pending.insert(index, range);
            self.debug_assert_pending_bytes();
            return;
        }

        let span = usize::try_from(merge_end - merge_start).expect("flush merge span fits usize");
        let mut merged = vec![0u8; span];
        // 按 submit_seq 升序覆盖：后提交的字节覆盖先提交的字节。
        let mut sources = self.pending[first_affected..last_affected]
            .iter()
            .collect::<Vec<_>>();
        sources.push(&range);
        sources.sort_by_key(|source| source.submit_seq);
        let mut due_at = range.due_at;
        let mut first_seen = range.first_seen;
        let mut submit_seq = range.submit_seq;
        for source in sources {
            let offset = usize::try_from(source.start - merge_start).expect("flush merge offset");
            merged[offset..offset + source.len()].copy_from_slice(&source.data);
            due_at = due_at.min(source.due_at);
            first_seen = first_seen.min(source.first_seen);
            submit_seq = submit_seq.max(source.submit_seq);
        }

        let removed_bytes: usize = self.pending[first_affected..last_affected]
            .iter()
            .map(FlushRange::len)
            .sum();
        self.pending_bytes = self.pending_bytes - removed_bytes + span;
        self.pending.splice(
            first_affected..last_affected,
            [FlushRange::new(
                merge_start,
                Arc::from(merged),
                due_at,
                first_seen,
                submit_seq,
            )],
        );
        self.debug_assert_pending_bytes();
    }

    fn debug_assert_pending_bytes(&self) {
        debug_assert_eq!(
            self.pending_bytes,
            self.pending.iter().map(FlushRange::len).sum::<usize>(),
            "flush pending byte accounting drifted"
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

    /// 选出本轮要派发的范围，并把它们移入 `inflight`。
    ///
    /// 选择顺序是最老优先（`due_at` 早的先选）：
    /// - `force` 为真（`flush_and_wait`/quiesce）时忽略 TTL，全选；
    /// - 否则先选 `due_at <= now` 的范围；
    /// - 若 pending 字节超过 `pending_limit_bytes`，额外从最老的范围开始选，
    ///   直到释放够容量或达到 `batch_max_bytes`。
    ///
    /// `batch_max_bytes` 是软上限：单个范围超过它时仍然整段发出，不拆分。
    /// pending 在 `submit` 时已经合并过相邻范围，所以选出的子集不会出现相邻项，
    /// 派发阶段不需要再次合并。
    pub(crate) fn take_batch(
        &mut self,
        now: Instant,
        force: bool,
        pending_limit_bytes: usize,
        batch_max_bytes: usize,
    ) -> Vec<FlushRange> {
        debug_assert!(self.inflight.is_empty());
        if self.pending.is_empty() {
            return Vec::new();
        }

        let must_free = self.pending_bytes.saturating_sub(pending_limit_bytes);
        let mut order = (0..self.pending.len()).collect::<Vec<_>>();
        order.sort_by_key(|&index| (self.pending[index].due_at, self.pending[index].start));

        let mut chosen = vec![false; self.pending.len()];
        let mut chosen_bytes = 0usize;
        let mut freed_bytes = 0usize;
        for index in order {
            let range = &self.pending[index];
            let due = force || range.due_at <= now;
            let capacity_pressure = freed_bytes < must_free;
            if !due && !capacity_pressure {
                continue;
            }
            if chosen_bytes > 0 && chosen_bytes + range.len() > batch_max_bytes {
                continue;
            }
            chosen[index] = true;
            chosen_bytes += range.len();
            freed_bytes += range.len();
        }

        if !chosen.iter().any(|&flag| flag) {
            return Vec::new();
        }

        let mut batch = Vec::new();
        let mut index = self.pending.len();
        while index > 0 {
            index -= 1;
            if chosen[index] {
                let range = self.pending.remove(index);
                self.pending_bytes -= range.len();
                batch.push(range);
            }
        }
        batch.reverse();
        self.debug_assert_pending_bytes();
        debug_assert!(
            batch.windows(2).all(|pair| pair[0].end() < pair[1].start),
            "flush pending must be normalized before dispatch"
        );
        self.inflight = batch.clone();
        batch
    }

    /// 远端写成功后只清除本批 inflight 中的这一段，本地权威性立即失效。
    pub(crate) fn ack(&mut self, start: u64, len: usize) {
        let end = start + len as u64;
        let before = self.inflight.len();
        self.inflight
            .retain(|range| !(range.start == start && range.end() == end));
        debug_assert_eq!(self.inflight.len() + 1, before, "flush ack range missing");
    }

    /// 远端写失败时把这一段退回 pending，保留原来的 due_at 以便尽快重试。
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
        self.insert_range(range);
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub(crate) fn debug_ranges(&self) -> Vec<crate::test_support::FlushRangeSnapshot> {
        self.pending
            .iter()
            .map(|range| crate::test_support::FlushRangeSnapshot {
                start: range.start,
                len: range.len(),
                inflight: false,
                due: range.due_at,
                first_seen: range.first_seen,
            })
            .chain(
                self.inflight
                    .iter()
                    .map(|range| crate::test_support::FlushRangeSnapshot {
                        start: range.start,
                        len: range.len(),
                        inflight: true,
                        due: range.due_at,
                        first_seen: range.first_seen,
                    }),
            )
            .collect()
    }
}

#[cfg(test)]
mod tests {
    use super::{FlushPolicy, FlushState};
    use std::time::{Duration, Instant};

    const LIMIT: usize = 64 * 1024;
    const BATCH_MAX: usize = 16 * 1024;

    fn submit(flush: &mut FlushState, start: u64, data: &[u8], policy: FlushPolicy, now: Instant) {
        flush.submit(start, data, policy, now);
    }

    #[test]
    fn submit_merges_adjacent_ranges() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        submit(&mut flush, 0, &[1, 2], FlushPolicy::Immediate, now);
        submit(&mut flush, 2, &[3, 4], FlushPolicy::Immediate, now);

        assert_eq!(flush.pending_range_count(), 1);
        assert_eq!(&*flush.pending[0].data, &[1, 2, 3, 4]);
        assert_eq!(flush.pending_bytes(), 4);
    }

    #[test]
    fn later_submit_overwrites_pending_bytes() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        submit(&mut flush, 0, &[1, 2, 3, 4], FlushPolicy::Immediate, now);
        submit(&mut flush, 1, &[9, 9], FlushPolicy::Immediate, now);

        assert_eq!(flush.pending_range_count(), 1);
        assert_eq!(&*flush.pending[0].data, &[1, 9, 9, 4]);
        assert_eq!(flush.pending_bytes(), 4);
    }

    #[test]
    fn submit_keeps_disjoint_ranges_sorted() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        submit(&mut flush, 10, &[1], FlushPolicy::Immediate, now);
        submit(&mut flush, 0, &[2], FlushPolicy::Immediate, now);

        assert_eq!(flush.pending_range_count(), 2);
        assert_eq!(flush.pending[0].start, 0);
        assert_eq!(flush.pending[1].start, 10);
        assert_eq!(flush.pending_bytes(), 2);
    }

    #[test]
    fn merge_keeps_the_earliest_due_at() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        submit(&mut flush, 0, &[1], FlushPolicy::Immediate, now);
        submit(
            &mut flush,
            1,
            &[2],
            FlushPolicy::Hold {
                ttl: Duration::from_secs(3),
            },
            now,
        );

        assert_eq!(flush.pending_range_count(), 1);
        assert_eq!(flush.pending[0].due_at, now);
        assert_eq!(flush.pending[0].first_seen, now);
    }

    #[test]
    fn hold_defers_dispatch_until_the_ttl_expires() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        submit(
            &mut flush,
            0,
            &[1],
            FlushPolicy::Hold {
                ttl: Duration::from_secs(3),
            },
            now,
        );

        assert!(flush.take_batch(now, false, LIMIT, BATCH_MAX).is_empty());
        assert_eq!(flush.due_range_count(now + Duration::from_secs(3)), 1);
        assert_eq!(
            flush
                .take_batch(now + Duration::from_secs(3), false, LIMIT, BATCH_MAX)
                .len(),
            1
        );
    }

    #[test]
    fn force_ignores_the_ttl() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        submit(
            &mut flush,
            0,
            &[1],
            FlushPolicy::Hold {
                ttl: Duration::from_secs(3),
            },
            now,
        );

        assert_eq!(flush.take_batch(now, true, LIMIT, BATCH_MAX).len(), 1);
    }

    #[test]
    fn capacity_pressure_dispatches_the_oldest_range_before_its_ttl() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        submit(
            &mut flush,
            4,
            &[2],
            FlushPolicy::Hold {
                ttl: Duration::from_secs(3),
            },
            now,
        );
        submit(
            &mut flush,
            0,
            &[1],
            FlushPolicy::Hold {
                ttl: Duration::from_secs(3),
            },
            now + Duration::from_millis(1),
        );

        let batch = flush.take_batch(now, false, 1, BATCH_MAX);

        assert_eq!(batch.len(), 1);
        assert_eq!(batch[0].start, 4);
        assert_eq!(flush.pending_range_count(), 1);
        assert_eq!(flush.pending_bytes(), 1);
    }

    #[test]
    fn batch_stops_at_the_byte_cap_but_never_splits_a_range() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        submit(&mut flush, 0, &[1u8; 4], FlushPolicy::Immediate, now);
        submit(&mut flush, 16, &[2u8; 4], FlushPolicy::Immediate, now);
        submit(&mut flush, 32, &[3u8; 4], FlushPolicy::Immediate, now);

        let batch = flush.take_batch(now, false, LIMIT, 8);
        assert_eq!(batch.len(), 2);
        assert_eq!(flush.pending_bytes(), 4);

        let mut flush = FlushState::default();
        submit(&mut flush, 0, &[1u8; 32], FlushPolicy::Immediate, now);
        assert_eq!(flush.take_batch(now, false, LIMIT, 8).len(), 1);
    }

    #[test]
    fn overlay_reports_missing_gaps() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        submit(&mut flush, 100, &[7, 8], FlushPolicy::Immediate, now);
        let mut block = [0u8; 16];

        let gaps = flush.overlay_block(96, &mut block).unwrap();

        assert_eq!(&block[4..6], &[7, 8]);
        assert_eq!(gaps, vec![96..100, 102..112]);
    }

    #[test]
    fn inflight_ranges_block_submission_and_serve_reads() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        submit(&mut flush, 0, &[1, 2, 3, 4], FlushPolicy::Immediate, now);
        let batch = flush.take_batch(now, false, LIMIT, BATCH_MAX);
        assert_eq!(batch.len(), 1);
        assert!(flush.overlaps_inflight(3, 2));
        assert!(!flush.overlaps_inflight(4, 1));

        let mut block = [0u8; 4];
        let gaps = flush.overlay_block(0, &mut block).unwrap();
        assert!(gaps.is_empty());
        assert_eq!(&block, &[1, 2, 3, 4]);

        flush.ack(0, 4);
        assert!(flush.is_idle());

        // ack 之后同一字节按远端处理，不再由 flush 覆盖。
        assert!(!flush.block_has_data(0, 4));
    }

    #[test]
    fn requeue_returns_failed_range_to_pending_without_extending_ttl() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        submit(
            &mut flush,
            8,
            &[5],
            FlushPolicy::Hold {
                ttl: Duration::from_secs(3),
            },
            now,
        );
        let batch = flush.take_batch(now, true, LIMIT, BATCH_MAX);
        assert_eq!(batch.len(), 1);

        flush.requeue(8, 1);

        assert!(!flush.is_idle());
        assert_eq!(flush.pending_range_count(), 1);
        assert_eq!(flush.inflight_range_count(), 0);
        assert_eq!(&*flush.pending[0].data, &[5]);
        // 重试不延长 TTL：due_at 仍是第一次提交算出来的值。
        assert_eq!(flush.pending[0].due_at, now + Duration::from_secs(3));
        assert_eq!(flush.pending[0].first_seen, now);
    }
}
