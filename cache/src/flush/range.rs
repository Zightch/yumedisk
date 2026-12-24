use std::sync::Arc;
use std::time::Instant;
/// 范围内部的一段连续数据。
///
/// 每段恰好持有有效字节；整段复用引用，局部裁剪只保留仍可见的部分。
#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) struct FlushSegment {
    pub(super) start: u64,
    pub(super) data: Arc<[u8]>,
    submit_seq: u64,
}

impl FlushSegment {
    pub(super) fn end(&self) -> u64 {
        self.start + self.data.len() as u64
    }

    pub(super) fn bytes(&self) -> &[u8] {
        &self.data
    }

    /// 裁出 `start..end` 这一段，并把保留的字节复制成独立的紧凑缓冲。
    ///
    /// 被裁剪的片段如果继续共享整块旧 `Arc`，一个小碎片就会保住整份旧缓冲：
    /// 远端写阻塞时，反复只错开少量字节的大范围覆盖会留下许多小碎片，pending
    /// 字节数很小而实际内存持续增长。裁剪时复制保留字节，使分段 backing 长度
    /// 与计入的容量一致；相邻追加/完整覆盖仍然只移动或切分引用。
    fn compact_slice(&self, start: u64, end: u64) -> Self {
        debug_assert!(self.start <= start && start < end && end <= self.end());
        let source = usize::try_from(start - self.start).expect("flush segment trim source offset");
        let len = usize::try_from(end - start).expect("flush segment trim length");
        Self {
            start,
            data: Arc::from(&self.data[source..source + len]),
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
    pub(super) segments: Vec<FlushSegment>,
    /// 最早允许派发的时刻；合并时取范围内最早值，后写不延长。
    pub(crate) due_at: Instant,
    /// 第一次提交的时刻；诊断用它算最老 pending 年龄。
    pub(crate) first_seen: Instant,
    /// 提交顺序；合并后取最大值，覆盖时按它从小到大写入。
    pub(crate) submit_seq: u64,
    /// 这段范围连续写远端失败的次数。
    pub(super) failures: u32,
    /// 失败退避后的最早重试时刻；`None` 表示没有失败历史。
    pub(super) retry_at: Option<Instant>,
}

impl FlushRange {
    pub(super) fn merge(self, removed: Vec<Self>) -> Self {
        let range = self;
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

        Self::from_segments(segments, due_at, first_seen, submit_seq, failures, retry_at)
    }

    pub(super) fn new(
        start: u64,
        data: Arc<[u8]>,
        due_at: Instant,
        first_seen: Instant,
        submit_seq: u64,
    ) -> Self {
        Self::from_segments(
            vec![FlushSegment {
                start,
                data,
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

    /// 两端偏移分别受目标块和分段长度限制，交集内的相对偏移一定能放入 usize。
    pub(super) fn overlay(&self, base: u64, end: u64, target: &mut [u8]) {
        let first = self
            .segments
            .partition_point(|segment| segment.end() <= base);
        for segment in &self.segments[first..] {
            if segment.start >= end {
                break;
            }
            let start = segment.start.max(base);
            let len = (end.min(segment.end()) - start) as usize;
            let dst = (start - base) as usize;
            let src = (start - segment.start) as usize;
            target[dst..dst + len].copy_from_slice(&segment.data[src..src + len]);
        }
    }

    /// 加入 TTL 与失败退避后的最早可派发时刻。
    pub(super) fn ready_at(&self) -> Instant {
        match self.retry_at {
            Some(retry_at) => self.due_at.max(retry_at),
            None => self.due_at,
        }
    }

    /// 失败退避是否已经到期。未失败过的范围始终为真。
    pub(super) fn retry_ready(&self, now: Instant) -> bool {
        self.retry_at.is_none_or(|retry_at| now >= retry_at)
    }

    /// 单段直接借用；多段在 send worker 持锁区外只展平一次。
    pub(crate) fn flatten(&self) -> std::borrow::Cow<'_, [u8]> {
        if let [segment] = self.segments.as_slice() {
            return std::borrow::Cow::Borrowed(segment.bytes());
        }
        let mut buffer = Vec::with_capacity(self.len());
        for segment in &self.segments {
            buffer.extend_from_slice(segment.bytes());
        }
        std::borrow::Cow::Owned(buffer)
    }
}

/// 把一个分段按“覆盖旧分段”的语义写入有序分段表。
///
/// 被完全覆盖的分段直接丢弃；部分覆盖时，裁剪出的 left/right 片段复制保留
/// 的字节（`FlushSegment::compact_slice`），不再共享整块旧缓冲。相邻追加不
/// 经过裁剪，只插入引用。返回后 `segments` 仍按 `start` 升序且互不重叠。
fn insert_segment(segments: &mut Vec<FlushSegment>, segment: FlushSegment) {
    if segments
        .last()
        .is_none_or(|last| last.end() <= segment.start)
    {
        segments.push(segment);
        return;
    }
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
