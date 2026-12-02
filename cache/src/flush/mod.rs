use std::collections::HashSet;
use std::ops::Range;
use std::sync::Arc;
use std::time::{Duration, Instant};

/// 远端写失败后的第一次重试延迟。
const RETRY_BASE_DELAY: Duration = Duration::from_millis(10);
/// 连续失败时的退避上限；网络盘短时故障通常在这个量级内恢复。
const RETRY_MAX_DELAY: Duration = Duration::from_secs(1);

/// 有界指数退避：10ms、20ms、40ms……最多 1s。
///
/// 下限 10ms 足以让快速失败的后端停止空转，又不会让偶发抖动能明显拖慢
/// flush；上限 1s 保证持续故障时仍能周期性探测恢复，同时不超过
/// `flush_and_wait` 的常规超时量级。
fn retry_backoff(failures: u32) -> Duration {
    let exponent = failures.saturating_sub(1).min(16);
    let millis = RETRY_BASE_DELAY.as_millis() as u64 * (1u64 << exponent);
    Duration::from_millis(millis.min(RETRY_MAX_DELAY.as_millis() as u64))
}

/// 一次提交的派发策略。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum FlushPolicy {
    /// 立即可派发：整块覆盖写、large write 旁路。
    Immediate,
    /// 在 TTL 窗口内等待后续提交合并，`due_at = now + ttl`。
    Hold { ttl: Duration },
}

/// 范围内部的一段连续数据。
///
/// `data` + `offset` + `len` 允许合并/覆盖时只切分引用，不复制字节。
#[derive(Debug, Clone, PartialEq, Eq)]
struct FlushSegment {
    start: u64,
    data: Arc<[u8]>,
    offset: usize,
    len: usize,
    submit_seq: u64,
}

impl FlushSegment {
    fn end(&self) -> u64 {
        self.start + self.len as u64
    }

    fn bytes(&self) -> &[u8] {
        &self.data[self.offset..self.offset + self.len]
    }

    /// 裁出 `start..end` 这一段，并把保留的字节复制成独立的紧凑缓冲。
    ///
    /// 被裁剪的片段如果继续共享整块旧 `Arc`，一个小碎片就会保住整份旧缓冲：
    /// 远端写阻塞时，反复只错开少量字节的大范围覆盖会留下许多小碎片，pending
    /// 字节数很小而实际内存持续增长。裁剪时复制保留字节，使分段 backing 长度
    /// 与计入的容量一致；相邻追加/完整覆盖仍然只移动或切分引用。
    fn compact_slice(&self, start: u64, end: u64) -> Self {
        debug_assert!(self.start <= start && start < end && end <= self.end());
        let source = self.offset
            + usize::try_from(start - self.start).expect("flush segment trim source offset");
        let len = usize::try_from(end - start).expect("flush segment trim length");
        Self {
            start,
            data: Arc::from(&self.data[source..source + len]),
            offset: 0,
            len,
            submit_seq: self.submit_seq,
        }
    }
}

/// 一段已接收、尚未写成远端写请求的脏数据。
///
/// 范围由若干互不重叠的分段组成；相邻提交合并时只追加/切分分段引用，
/// 不再在全局状态锁内把整段数据重新分配、复制。需要连续字节时
/// （派发远端写、测试断言）调用 `flatten` 做一次线性展平。
#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct FlushRange {
    pub(crate) start: u64,
    segments: Vec<FlushSegment>,
    /// 最早允许派发的时刻；合并时取范围内最早值，后写不延长。
    pub(crate) due_at: Instant,
    /// 第一次提交的时刻；诊断用它算最老 pending 年龄。
    pub(crate) first_seen: Instant,
    /// 提交顺序；合并后取最大值，覆盖时按它从小到大写入。
    pub(crate) submit_seq: u64,
    /// 这段范围连续写远端失败的次数。
    failures: u32,
    /// 失败退避后的最早重试时刻；`None` 表示没有失败历史。
    retry_at: Option<Instant>,
}

impl FlushRange {
    fn new(
        start: u64,
        data: Arc<[u8]>,
        due_at: Instant,
        first_seen: Instant,
        submit_seq: u64,
    ) -> Self {
        let len = data.len();
        Self::from_segments(
            vec![FlushSegment {
                start,
                data,
                offset: 0,
                len,
                submit_seq,
            }],
            due_at,
            first_seen,
            submit_seq,
            0,
            None,
        )
    }

    fn from_segments(
        segments: Vec<FlushSegment>,
        due_at: Instant,
        first_seen: Instant,
        submit_seq: u64,
        failures: u32,
        retry_at: Option<Instant>,
    ) -> Self {
        let start = segments
            .first()
            .expect("flush range must contain at least one segment")
            .start;
        debug_assert!(
            segments
                .windows(2)
                .all(|pair| pair[0].end() == pair[1].start),
            "flush range segments must be contiguous and non-overlapping"
        );
        Self {
            start,
            segments,
            due_at,
            first_seen,
            submit_seq,
            failures,
            retry_at,
        }
    }

    pub(crate) fn end(&self) -> u64 {
        self.segments
            .last()
            .map(FlushSegment::end)
            .unwrap_or(self.start)
    }

    pub(crate) fn len(&self) -> usize {
        usize::try_from(self.end() - self.start).expect("flush range length fits usize")
    }

    fn overlaps(&self, start: u64, end: u64) -> bool {
        self.start < end && start < self.end()
    }

    /// 加入 TTL 与失败退避后的最早可派发时刻。
    fn ready_at(&self) -> Instant {
        match self.retry_at {
            Some(retry_at) => self.due_at.max(retry_at),
            None => self.due_at,
        }
    }

    /// 失败退避是否已经到期。未失败过的范围始终为真。
    fn retry_ready(&self, now: Instant) -> bool {
        self.retry_at.is_none_or(|retry_at| now >= retry_at)
    }

    /// 把分段拼成连续字节。只在真正派发远端写时调用一次。
    pub(crate) fn flatten(&self) -> Vec<u8> {
        let mut buffer = vec![0u8; self.len()];
        for segment in &self.segments {
            let offset = usize::try_from(segment.start - self.start)
                .expect("flush segment offset fits usize");
            buffer[offset..offset + segment.len].copy_from_slice(segment.bytes());
        }
        buffer
    }
}

/// 把一个分段按“覆盖旧分段”的语义写入有序分段表。
///
/// 被完全覆盖的分段直接丢弃；部分覆盖时，裁剪出的 left/right 片段复制保留
/// 的字节（`FlushSegment::compact_slice`），不再共享整块旧缓冲。相邻追加不
/// 经过裁剪，只插入引用。返回后 `segments` 仍按 `start` 升序且互不重叠。
fn insert_segment(segments: &mut Vec<FlushSegment>, segment: FlushSegment) {
    let segment_start = segment.start;
    let segment_end = segment.end();
    let first = segments.partition_point(|existing| existing.end() <= segment_start);
    let last = segments.partition_point(|existing| existing.start < segment_end);

    let left_piece = (first < last)
        .then(|| &segments[first])
        .filter(|left| left.start < segment_start)
        .map(|left| left.compact_slice(left.start, segment_start));
    let right_piece = (first < last)
        .then(|| &segments[last - 1])
        .filter(|right| right.end() > segment_end)
        .map(|right| right.compact_slice(segment_end, right.end()));

    let replacement = left_piece
        .into_iter()
        .chain(std::iter::once(segment))
        .chain(right_piece)
        .collect::<Vec<_>>();
    segments.splice(first..last, replacement);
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
    /// 正在等 pending 容量释放的提交者数量。
    ///
    /// 前台提交在 `pending_bytes + new_bytes > pending_limit_bytes` 时会让出锁等待；
    /// 此时如果调度器只按 TTL 选批（`pending_bytes == limit` 时 `must_free == 0`），
    /// 提交者可能白等一整个合并窗口。只要有等待者，`take_batch` 至少派发一个
    /// 最老范围，让容量推进。
    capacity_waiters: usize,
    /// 后台扫描因为容量不足停下时置位。
    ///
    /// 扫描不是等待线程，不能一直占着 `capacity_waiters`；但它在容量不足时
    /// 同样需要调度器立即派发一个最老范围，否则 pending 会一直顶在上限直到
    /// TTL。派发一次后自动清除，没有容量压力时不改变 TTL 语义。
    producer_capacity_pressure: bool,
}

impl FlushState {
    pub(crate) fn begin_capacity_wait(&mut self) {
        self.capacity_waiters += 1;
    }

    pub(crate) fn end_capacity_wait(&mut self) {
        self.capacity_waiters = self.capacity_waiters.saturating_sub(1);
    }

    /// 后台扫描被容量挡住：让调度器下一次选批至少派发一个最老范围。
    pub(crate) fn begin_producer_capacity_pressure(&mut self) {
        self.producer_capacity_pressure = true;
    }

    pub(crate) fn has_producer_capacity_pressure(&self) -> bool {
        self.producer_capacity_pressure
    }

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

    /// 已经到 TTL（且不在失败退避中）、可以派发的 pending 范围数；用于诊断。
    pub(crate) fn due_range_count(&self, now: Instant) -> usize {
        self.pending
            .iter()
            .filter(|range| range.ready_at() <= now)
            .count()
    }

    /// 距离下一个范围可派发还有多久；`None` 表示 pending 为空。
    pub(crate) fn next_due_in(&self, now: Instant) -> Option<Duration> {
        self.pending
            .iter()
            .map(|range| range.ready_at().saturating_duration_since(now))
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
    ///
    /// 合并只移动/切分 `Arc` 分段引用，不在锁内复制字节；相邻块的连续提交
    /// 因此是线性成本，而不是每次合并都重抄此前整段。
    fn insert_range(&mut self, range: FlushRange) {
        let new_end = range.end();
        let first_affected = self
            .pending
            .partition_point(|existing| existing.end() < range.start);
        let mut last_affected = first_affected;
        while last_affected < self.pending.len() {
            if self.pending[last_affected].start > new_end {
                break;
            }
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

        let removed = self
            .pending
            .drain(first_affected..last_affected)
            .collect::<Vec<_>>();
        let removed_bytes: usize = removed.iter().map(FlushRange::len).sum();

        let mut due_at = range.due_at;
        let mut first_seen = range.first_seen;
        let mut submit_seq = range.submit_seq;
        let mut failures = range.failures;
        let mut retry_at = range.retry_at;
        for existing in &removed {
            due_at = due_at.min(existing.due_at);
            first_seen = first_seen.min(existing.first_seen);
            submit_seq = submit_seq.max(existing.submit_seq);
            failures = failures.max(existing.failures);
            retry_at = match (retry_at, existing.retry_at) {
                (Some(left), Some(right)) => Some(left.max(right)),
                (left, right) => left.or(right),
            };
        }

        // 常见路径：新提交的序最大，直接沿用已有分段表、把新分段覆盖进去；
        // 相邻追加只需 push，不触碰旧分段的字节。
        let new_is_latest = removed
            .iter()
            .all(|existing| existing.submit_seq < range.submit_seq);
        let segments = if new_is_latest {
            let mut removed = removed;
            let mut segments = if removed.len() == 1 {
                removed.pop().unwrap().segments
            } else {
                let mut segments = Vec::new();
                for existing in removed {
                    segments.extend(existing.segments);
                }
                segments
            };
            for segment in range.segments {
                insert_segment(&mut segments, segment);
            }
            segments
        } else {
            // 重试范围可能比等待期间的新提交更旧：按 submit_seq 重放，保持
            // “后提交覆盖先提交”的语义。
            let mut all = Vec::new();
            for existing in removed {
                all.extend(existing.segments);
            }
            all.extend(range.segments);
            all.sort_by_key(|segment| segment.submit_seq);
            let mut segments = Vec::new();
            for segment in all {
                insert_segment(&mut segments, segment);
            }
            segments
        };

        let merged =
            FlushRange::from_segments(segments, due_at, first_seen, submit_seq, failures, retry_at);
        let merged_bytes = merged.len();
        self.pending_bytes = self.pending_bytes - removed_bytes + merged_bytes;
        self.pending.insert(first_affected, merged);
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
            let first = range
                .segments
                .partition_point(|segment| segment.end() <= block_base);
            for segment in &range.segments[first..] {
                if segment.start >= block_end {
                    break;
                }
                let copy_start = segment.start.max(block_base);
                let copy_end = segment.end().min(block_end);
                let target_offset = usize::try_from(copy_start - block_base)
                    .map_err(|_| crate::CacheError::ArithmeticOverflow("flush overlay offset"))?;
                let source_offset = segment.offset
                    + usize::try_from(copy_start - segment.start).map_err(|_| {
                        crate::CacheError::ArithmeticOverflow("flush overlay source")
                    })?;
                let length = usize::try_from(copy_end - copy_start)
                    .map_err(|_| crate::CacheError::ArithmeticOverflow("flush overlay length"))?;
                target[target_offset..target_offset + length]
                    .copy_from_slice(&segment.data[source_offset..source_offset + length]);
                covered[target_offset..target_offset + length].fill(true);
            }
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
    /// - `force` 为真（`flush_and_wait`/quiesce）时忽略 TTL；但处于失败退避中的
    ///   范围仍要等到 `retry_at`，避免后端持续失败时空转；
    /// - 否则先选 `due_at <= now` 的范围；
    /// - 若 pending 字节超过 `pending_limit_bytes`，额外从最老的范围开始选，
    ///   直到释放够容量或达到 `batch_max_bytes`；
    /// - 有前台提交者正等容量（`capacity_waiters > 0`）或后台扫描因容量停下
    ///   （`producer_capacity_pressure`）时，即使 pending 只是等于上限也至少
    ///   派发一个最老范围，避免提交/扫描白等一个合并窗口。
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
            self.producer_capacity_pressure = false;
            return Vec::new();
        }

        let producer_pressure = self.producer_capacity_pressure;
        let must_free = self.pending_bytes.saturating_sub(pending_limit_bytes);
        // 有前台提交者在等容量或后台扫描被容量挡住时，即使 pending 正好等于
        // 上限（must_free 为 0）也必须至少派发一个最老范围；否则会白等到
        // 下一个 TTL 到期。
        let must_free = if self.capacity_waiters > 0 || producer_pressure {
            must_free.max(1)
        } else {
            must_free
        };
        let mut order = (0..self.pending.len()).collect::<Vec<_>>();
        order.sort_by_key(|&index| (self.pending[index].due_at, self.pending[index].start));

        let mut chosen = vec![false; self.pending.len()];
        let mut chosen_bytes = 0usize;
        let mut freed_bytes = 0usize;
        for index in order {
            let range = &self.pending[index];
            // 失败退避优先于 force/容量压力：立即重派只会让快速失败的后端空转。
            if !range.retry_ready(now) {
                continue;
            }
            let ttl_ready = force || range.ready_at() <= now;
            let capacity_pressure = freed_bytes < must_free;
            if !ttl_ready && !capacity_pressure {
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
            // 压力驱动下仍然选不出范围（通常全部处于失败退避中）：清掉一次性的
            // 后台压力，让调度器按 `next_due_in` 等到 `retry_at`，而不是立刻回到
            // 顶部空转。前台 `capacity_waiters` 的等待语义不受影响。
            self.producer_capacity_pressure = false;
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
        self.producer_capacity_pressure = false;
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

    /// 远端写失败时把这一段退回 pending，并按失败次数做有界指数退避。
    ///
    /// 数据与 `first_seen` 保留；`due_at` 改成下一次允许重试的时刻，
    /// 调度器的 `next_due_in` 会按这个时间等待，而不是立刻再派发。
    pub(crate) fn requeue(&mut self, start: u64, len: usize, now: Instant) {
        let end = start + len as u64;
        let position = self
            .inflight
            .iter()
            .position(|range| range.start == start && range.end() == end);
        let Some(position) = position else {
            debug_assert!(false, "flush requeue range missing");
            return;
        };
        let mut range = self.inflight.remove(position);
        range.failures = range.failures.saturating_add(1);
        let retry_at = now
            .checked_add(retry_backoff(range.failures))
            .unwrap_or(now);
        range.due_at = retry_at;
        range.retry_at = Some(retry_at);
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
    use super::{FlushPolicy, FlushRange, FlushState};
    use std::sync::Arc;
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
        assert_eq!(flush.pending[0].flatten(), vec![1, 2, 3, 4]);
        assert_eq!(flush.pending_bytes(), 4);
    }

    #[test]
    fn later_submit_overwrites_pending_bytes() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        submit(&mut flush, 0, &[1, 2, 3, 4], FlushPolicy::Immediate, now);
        submit(&mut flush, 1, &[9, 9], FlushPolicy::Immediate, now);

        assert_eq!(flush.pending_range_count(), 1);
        assert_eq!(flush.pending[0].flatten(), vec![1, 9, 9, 4]);
        assert_eq!(flush.pending_bytes(), 4);
    }

    #[test]
    fn partial_overwrite_compacts_trimmed_segments_to_their_len() {
        const BIG: usize = 64 * 1024;
        const CUT: usize = 4;
        let now = Instant::now();
        let mut flush = FlushState::default();
        // 一段很大的未写回数据，模拟远端写阻塞时 pending 里的大范围。
        let original: Arc<[u8]> = Arc::from(vec![7u8; BIG]);
        flush.insert_range(FlushRange::new(0, Arc::clone(&original), now, now, 0));
        flush.next_submit_seq = 1;
        assert_eq!(Arc::strong_count(&original), 2);

        // 只覆盖中间一小段：left/right 两个残留片段如果继续共享旧缓冲，
        // 各会保住整块 64 KiB；紧凑复制后 backing 长度应该等于片段长度。
        let middle = BIG / 2;
        submit(
            &mut flush,
            middle as u64,
            &[9u8; CUT],
            FlushPolicy::Immediate,
            now,
        );

        let range = &flush.pending[0];
        assert_eq!(range.start, 0);
        assert_eq!(range.len(), BIG);
        assert_eq!(flush.pending_bytes(), BIG);
        assert_eq!(range.segments.len(), 3);
        assert_eq!(range.segments[0].len, middle);
        assert_eq!(
            range.segments[0].data.len(),
            middle,
            "left trim kept the whole old buffer"
        );
        assert_eq!(range.segments[1].bytes(), &[9u8; CUT]);
        assert_eq!(range.segments[2].start, (middle + CUT) as u64);
        assert_eq!(range.segments[2].len, BIG - middle - CUT);
        assert_eq!(
            range.segments[2].data.len(),
            BIG - middle - CUT,
            "right trim kept the whole old buffer"
        );
        assert_eq!(range.segments[0].offset, 0);
        assert_eq!(range.segments[2].offset, 0);
        assert_eq!(
            Arc::strong_count(&original),
            1,
            "trimmed segments still reference the old backing buffer"
        );

        let flattened = range.flatten();
        assert_eq!(flattened.len(), BIG);
        assert!(flattened[..middle].iter().all(|&byte| byte == 7));
        assert!(
            flattened[middle..middle + CUT]
                .iter()
                .all(|&byte| byte == 9)
        );
        assert!(flattened[middle + CUT..].iter().all(|&byte| byte == 7));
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
    fn capacity_waiter_forces_progress_when_pending_equals_the_limit() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        let hold = FlushPolicy::Hold {
            ttl: Duration::from_secs(30),
        };
        submit(&mut flush, 0, &[1u8; 4], hold, now);
        submit(&mut flush, 16, &[2u8; 4], hold, now);
        assert_eq!(flush.pending_bytes(), 8);

        // 没有等待者：pending 正好等于上限，TTL 未到就不提前派发。
        assert!(flush.take_batch(now, false, 8, BATCH_MAX).is_empty());

        // 有等待者：至少派发一个最老范围，且只派发够用为止。
        flush.begin_capacity_wait();
        let batch = flush.take_batch(now, false, 8, BATCH_MAX);
        assert_eq!(batch.len(), 1);
        assert_eq!(batch[0].start, 0);
        assert_eq!(flush.pending_bytes(), 4);
        flush.end_capacity_wait();
        flush.ack(0, 4);

        // 等待者退出后回到 TTL 语义：剩下的范围仍要等到期。
        assert!(flush.take_batch(now, false, 8, BATCH_MAX).is_empty());
    }

    #[test]
    fn producer_capacity_pressure_forces_progress_once() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        let hold = FlushPolicy::Hold {
            ttl: Duration::from_secs(30),
        };
        submit(&mut flush, 0, &[1u8; 4], hold, now);
        submit(&mut flush, 16, &[2u8; 4], hold, now);

        assert!(flush.take_batch(now, false, 8, BATCH_MAX).is_empty());
        flush.begin_producer_capacity_pressure();
        let batch = flush.take_batch(now, false, 8, BATCH_MAX);
        assert_eq!(batch.len(), 1);
        assert_eq!(batch[0].start, 0);
        assert!(!flush.has_producer_capacity_pressure());
        flush.ack(0, 4);

        // 压力只作用一次，不改变后续范围的 TTL。
        assert!(flush.take_batch(now, false, 8, BATCH_MAX).is_empty());
    }

    #[test]
    fn producer_pressure_clears_when_only_backoff_ranges_remain() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        submit(&mut flush, 0, &[1u8; 4], FlushPolicy::Immediate, now);
        assert_eq!(flush.take_batch(now, true, LIMIT, BATCH_MAX).len(), 1);
        flush.requeue(0, 4, now);
        // pending 已满（limit=0）且唯一范围在退避中。
        flush.begin_producer_capacity_pressure();

        assert!(flush.take_batch(now, false, 0, BATCH_MAX).is_empty());
        assert!(
            !flush.has_producer_capacity_pressure(),
            "empty pressure-driven batch must clear the one-shot pressure"
        );
        // 连续调用不会被压力拖入空转；调度器会按 next_due_in 等待。
        assert!(flush.take_batch(now, false, 0, BATCH_MAX).is_empty());
        assert_eq!(flush.next_due_in(now), Some(Duration::from_millis(10)));
        assert_eq!(
            flush
                .take_batch(now + Duration::from_millis(10), false, 0, BATCH_MAX)
                .len(),
            1
        );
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
    fn overlay_uses_the_latest_bytes_after_a_partial_overwrite() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        submit(&mut flush, 0, &[1u8; 8], FlushPolicy::Immediate, now);
        submit(&mut flush, 2, &[9u8; 3], FlushPolicy::Immediate, now);

        let mut block = [0u8; 8];
        let gaps = flush.overlay_block(0, &mut block).unwrap();

        assert!(gaps.is_empty());
        assert_eq!(block, [1, 1, 9, 9, 9, 1, 1, 1]);
    }

    #[test]
    fn inflight_ranges_block_submission_and_serve_reads() {
        let now = Instant::now();
        let mut flush = FlushState::default();
        submit(&mut flush, 0, &[1, 2, 3, 4], FlushPolicy::Immediate, now);
        let batch = flush.take_batch(now, false, LIMIT, BATCH_MAX);
        assert_eq!(batch.len(), 1);
        // 半开区间 [3, 5) 与 inflight [0, 4) 重叠；[4, 8) 正好接在后面。
        assert!(flush.overlaps_inflight(3, 5));
        assert!(!flush.overlaps_inflight(4, 8));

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
    fn failed_range_retries_after_bounded_exponential_backoff() {
        let mut now = Instant::now();
        let first_seen = now;
        let mut flush = FlushState::default();
        submit(&mut flush, 8, &[5], FlushPolicy::Immediate, now);
        let batch = flush.take_batch(now, true, LIMIT, BATCH_MAX);
        assert_eq!(batch.len(), 1);

        let mut delays = Vec::new();
        for _ in 0..12 {
            flush.requeue(8, 1, now);
            let range = &flush.pending[0];
            let retry_at = range.due_at;
            delays.push(retry_at.saturating_duration_since(now));
            assert_eq!(range.flatten(), vec![5]);
            assert_eq!(range.first_seen, first_seen);
            // 失败后即使 force 也不能立即重派，调度器会按 retry_at 等待。
            assert!(flush.take_batch(now, true, LIMIT, BATCH_MAX).is_empty());
            assert_eq!(flush.next_due_in(now), Some(retry_at - now));
            now = retry_at;
            assert_eq!(flush.take_batch(now, true, LIMIT, BATCH_MAX).len(), 1);
        }

        assert_eq!(delays[0], Duration::from_millis(10));
        assert_eq!(delays[1], Duration::from_millis(20));
        assert_eq!(delays[2], Duration::from_millis(40));
        assert!(delays.windows(2).all(|pair| pair[0] <= pair[1]));
        assert_eq!(delays.last(), Some(&Duration::from_secs(1)));

        // 成功 ack 后失败历史随范围一起消失。
        flush.ack(8, 1);
        assert!(flush.is_idle());
        assert_eq!(flush.pending_bytes(), 0);
    }

    #[test]
    fn adjacent_block_submissions_do_not_recopy_the_merged_span() {
        const BLOCK: usize = 4096;
        const BLOCKS: usize = 4096;
        let now = Instant::now();
        let mut flush = FlushState::default();
        let mut pointers = Vec::with_capacity(BLOCKS);

        for block in 0..BLOCKS {
            let data = vec![(block % 251) as u8; BLOCK];
            submit(
                &mut flush,
                (block * BLOCK) as u64,
                &data,
                FlushPolicy::Immediate,
                now,
            );
            let range = &flush.pending[0];
            assert_eq!(range.segments.len(), block + 1);
            pointers.push(range.segments.last().unwrap().data.as_ptr());
        }

        assert_eq!(flush.pending_range_count(), 1);
        assert_eq!(flush.pending_bytes(), BLOCK * BLOCKS);
        let range = &flush.pending[0];
        for (block, pointer) in pointers.iter().enumerate() {
            assert_eq!(
                range.segments[block].data.as_ptr(),
                *pointer,
                "segment {block} was reallocated during an adjacent merge"
            );
        }

        // 后写覆盖先写：改第一块的前两个字节。相邻合并阶段不复制旧段（上面已断言），
        // 但这里被裁出来的 4094 字节片段会复制成紧凑缓冲，不再共享整块 4 KiB 旧段；
        // 其余分段仍然只移动引用。
        submit(&mut flush, 0, &[0xAA, 0xBB], FlushPolicy::Immediate, now);
        let range = &flush.pending[0];
        assert_eq!(range.segments.len(), BLOCKS + 1);
        assert_eq!(range.segments[0].bytes(), &[0xAA, 0xBB]);
        assert_eq!(range.segments[1].start, 2);
        assert_eq!(range.segments[1].len, BLOCK - 2);
        assert_eq!(range.segments[1].data.len(), BLOCK - 2);
        assert_eq!(range.segments[2].data.as_ptr(), pointers[1]);

        let flattened = range.flatten();
        assert_eq!(flattened.len(), BLOCK * BLOCKS);
        assert_eq!(&flattened[..4], &[0xAA, 0xBB, 0, 0]);
        assert_eq!(&flattened[BLOCK..BLOCK + 2], &[1, 1]);

        let batch = flush.take_batch(now, true, usize::MAX, usize::MAX);
        assert_eq!(batch.len(), 1);
        assert_eq!(batch[0].flatten().len(), BLOCK * BLOCKS);
        flush.ack(0, BLOCK * BLOCKS);
        assert!(flush.is_idle());
    }

    #[test]
    fn requeue_returns_failed_range_to_pending_and_preserves_data() {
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

        flush.requeue(8, 1, now);

        assert!(!flush.is_idle());
        assert_eq!(flush.pending_range_count(), 1);
        assert_eq!(flush.inflight_range_count(), 0);
        assert_eq!(flush.pending[0].flatten(), vec![5]);
        // 数据与首次提交时间保留；due_at 改成退避后的重试时间。
        assert_eq!(flush.pending[0].first_seen, now);
        assert_eq!(flush.pending[0].due_at, now + Duration::from_millis(10));
    }
}
