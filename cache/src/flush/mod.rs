use crate::CacheFault;
mod range;
#[cfg(test)]
mod tests;
pub(crate) use range::FlushRange;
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

fn epoch_is_after(epoch: u64, start_epoch: u64) -> bool {
    epoch != start_epoch && epoch.wrapping_sub(start_epoch) < (1u64 << 63)
}

/// 一次提交的派发策略。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum FlushPolicy {
    /// 立即可派发：整块覆盖写、large write 旁路。
    Immediate,
    /// 在 TTL 窗口内等待后续提交合并，`due_at = now + ttl`。
    Hold { ttl: Duration },
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Submission {
    Accepted,
    Inflight,
    Capacity,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct FlushMutation {
    epoch: u64,
    start: u64,
    end: u64,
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
    mutation_epoch: u64,
    inflight: Vec<FlushRange>,
    /// 正在进行 span 整段读的起始纪元。只有存在观察者时才记录变更范围；
    /// 最后一个观察者结束后清空，避免后台持续写多时无限积累。
    active_span_reads: Vec<u64>,
    mutation_log: Vec<FlushMutation>,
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
    /// 远端读开始与安装之间，提交、确认或退回均会使附带块需要重新裁决。
    pub(crate) fn mutation_epoch(&self) -> u64 {
        self.mutation_epoch
    }

    /// 记录一次 span 整段读的起点。读取期间发生的 flush 变更按范围登记，
    /// 读完只重判被这些范围覆盖的块，不再因为任意无关 flush 变更放弃整段。
    pub(crate) fn begin_span_read(&mut self) -> u64 {
        self.prune_mutation_log();
        let epoch = self.mutation_epoch;
        self.active_span_reads.push(epoch);
        epoch
    }

    /// 结束一次 span 整段读，返回起点之后发生过的 flush 变更范围。
    pub(crate) fn finish_span_read(&mut self, start_epoch: u64) -> Vec<(u64, u64)> {
        if let Some(index) = self
            .active_span_reads
            .iter()
            .position(|&epoch| epoch == start_epoch)
        {
            self.active_span_reads.swap_remove(index);
        }
        let mutations = self
            .mutation_log
            .iter()
            .copied()
            .filter(|mutation| epoch_is_after(mutation.epoch, start_epoch))
            .map(|mutation| (mutation.start, mutation.end))
            .collect();
        self.prune_mutation_log();
        mutations
    }

    fn record_mutation(&mut self, start: u64, end: u64) {
        self.mutation_epoch = self.mutation_epoch.wrapping_add(1);
        if self.active_span_reads.is_empty() {
            return;
        }
        self.mutation_log.push(FlushMutation {
            epoch: self.mutation_epoch,
            start,
            end,
        });
        self.prune_mutation_log();
    }

    fn prune_mutation_log(&mut self) {
        if self.active_span_reads.is_empty() {
            self.mutation_log.clear();
            return;
        }
        let Some(min_start) = self.active_span_reads.iter().copied().min() else {
            self.mutation_log.clear();
            return;
        };
        self.mutation_log
            .retain(|mutation| epoch_is_after(mutation.epoch, min_start));
    }

    /// 前台写、淘汰、后台扫描共用。整批先判定再提交，禁止部分提交后让出锁。
    pub(crate) fn try_submit<'a>(
        &mut self,
        ranges: impl Iterator<Item = (u64, &'a [u8])> + Clone,
        policy: FlushPolicy,
        limit: usize,
    ) -> Submission {
        let mut bytes = 0usize;
        for (start, data) in ranges.clone() {
            let end = start + data.len() as u64;
            if self.overlaps_inflight(start, end) {
                return Submission::Inflight;
            }
            bytes = bytes.saturating_add(self.additional_bytes(start, end));
        }
        // 完整覆盖不扩容；空队列必须允许单次超限提交，避免永久阻塞。
        if self.pending_bytes != 0 && bytes > limit.saturating_sub(self.pending_bytes) {
            return Submission::Capacity;
        }
        let now = Instant::now();
        for (start, data) in ranges {
            self.submit(start, data, policy, now);
        }
        Submission::Accepted
    }

    /// pending 按地址有序且互斥；提交者提供的范围彼此也不相交。
    fn additional_bytes(&self, start: u64, end: u64) -> usize {
        let mut bytes = (end - start) as usize;
        for range in Self::overlapping(&self.pending, start, end) {
            bytes -= (end.min(range.end()) - start.max(range.start)) as usize;
        }
        bytes
    }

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

    #[cfg(test)]
    fn has_producer_capacity_pressure(&self) -> bool {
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

    /// pending 与派发后的 inflight 都按地址有序且内部不重叠。
    fn overlapping(ranges: &[FlushRange], start: u64, end: u64) -> &[FlushRange] {
        let first = ranges.partition_point(|range| range.end() <= start);
        let count = ranges[first..].partition_point(|range| range.start < end);
        &ranges[first..first + count]
    }

    fn overlaps_inflight(&self, start: u64, end: u64) -> bool {
        !Self::overlapping(&self.inflight, start, end).is_empty()
    }

    pub(crate) fn has_overlap(&self, start: u64, end: u64) -> bool {
        !Self::overlapping(&self.pending, start, end).is_empty()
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
    fn submit(&mut self, start: u64, data: &[u8], policy: FlushPolicy, now: Instant) {
        if data.is_empty() {
            return;
        }

        let due_at = match policy {
            FlushPolicy::Immediate => now,
            FlushPolicy::Hold { ttl } => now.checked_add(ttl).unwrap_or(now),
        };
        self.record_mutation(start, start + data.len() as u64);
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
    /// 相邻合并只移动 `Arc` 分段引用，局部裁剪只复制保留的部分；连续提交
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
            self.pending_bytes += range.len();
            self.pending.insert(first_affected, range);
            self.debug_assert_pending_bytes();
            return;
        }

        let removed = self
            .pending
            .drain(first_affected..last_affected)
            .collect::<Vec<_>>();
        let removed_bytes: usize = removed.iter().map(FlushRange::len).sum();

        let merged = range.merge(removed);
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
    ) -> Result<Vec<Range<u64>>, CacheFault> {
        let block_end = block_base
            .checked_add(target.len() as u64)
            .ok_or(CacheFault::ArithmeticOverflow("flush overlay block end"))?;
        // 两个有序集合互不重叠，按地址归并即可直接得到缺口，不分配逐字节位图。
        let mut pending = Self::overlapping(&self.pending, block_base, block_end);
        let mut inflight = Self::overlapping(&self.inflight, block_base, block_end);
        let mut cursor = block_base;
        let mut gaps = Vec::new();
        while !pending.is_empty() || !inflight.is_empty() {
            let next = match (pending.first(), inflight.first()) {
                (Some(a), Some(b)) if a.start < b.start => &mut pending,
                (_, Some(_)) => &mut inflight,
                _ => &mut pending,
            };
            let range = &next[0];
            *next = &next[1..];
            if cursor < range.start {
                gaps.push(cursor..range.start);
            }
            range.overlay(block_base, block_end, target);
            cursor = range.end();
        }
        if cursor < block_end {
            gaps.push(cursor..block_end);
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
        for index in order {
            let range = &self.pending[index];
            // 失败退避优先于 force/容量压力：立即重派只会让快速失败的后端空转。
            if !range.retry_ready(now) {
                continue;
            }
            let ttl_ready = force || range.ready_at() <= now;
            let capacity_pressure = chosen_bytes < must_free;
            if !ttl_ready && !capacity_pressure {
                continue;
            }
            if chosen_bytes > 0 && chosen_bytes + range.len() > batch_max_bytes {
                continue;
            }
            chosen[index] = true;
            chosen_bytes += range.len();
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
        self.record_mutation(start, end);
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
        self.record_mutation(start, end);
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
