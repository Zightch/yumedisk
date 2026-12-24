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
    assert_eq!(
        range.segments[0].data.len(),
        middle,
        "left trim kept the whole old buffer"
    );
    assert_eq!(range.segments[1].bytes(), &[9u8; CUT]);
    assert_eq!(range.segments[2].start, (middle + CUT) as u64);
    assert_eq!(
        range.segments[2].data.len(),
        BIG - middle - CUT,
        "right trim kept the whole old buffer"
    );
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

#[test]
fn overwrite_is_charged_only_for_new_bytes() {
    use super::Submission;
    let mut flush = FlushState::default();
    let mut write = |offset, bytes: &[u8]| {
        flush.try_submit(std::iter::once((offset, bytes)), FlushPolicy::Immediate, 6)
    };
    assert_eq!(write(0, &[1, 2]), Submission::Accepted);
    assert_eq!(write(4, &[5, 6]), Submission::Accepted);
    assert_eq!(write(1, &[8, 8, 8, 8]), Submission::Accepted);
    assert_eq!(write(0, &[9]), Submission::Accepted);
    assert_eq!(write(5, &[7, 7]), Submission::Capacity);
    assert_eq!(flush.pending_bytes(), 6);
    assert_eq!(flush.pending[0].flatten().as_ref(), &[9, 8, 8, 8, 8, 6]);
}

#[test]
fn batch_conflict_does_not_publish_a_partial_write() {
    use super::Submission;
    let mut flush = FlushState::default();
    let policy = FlushPolicy::Immediate;
    flush.submit(8, &[1], policy, Instant::now());
    flush.take_batch(Instant::now(), true, LIMIT, BATCH_MAX);
    let epoch = flush.mutation_epoch();
    let ranges = [(0, &[2][..]), (8, &[3][..])];
    assert_eq!(
        flush.try_submit(ranges.into_iter(), policy, LIMIT),
        Submission::Inflight
    );
    assert_eq!(flush.mutation_epoch(), epoch);
    assert_eq!(flush.pending_bytes(), 0);
}

#[test]
fn overlay_interleaves_pending_inflight_and_clipped_edges() {
    let now = Instant::now();
    let mut flush = FlushState::default();
    for start in [0, 8, 16] {
        flush.submit(start, &[1; 4], FlushPolicy::Immediate, now);
    }
    let batch = flush.take_batch(now, false, LIMIT, BATCH_MAX);
    assert!(matches!(batch[0].flatten(), std::borrow::Cow::Borrowed(_)));
    for start in [4, 13] {
        flush.submit(start, &[2; 3], FlushPolicy::Immediate, now);
    }
    let mut block = [0; 16];
    let gaps = flush.overlay_block(2, &mut block).unwrap();
    assert_eq!(gaps, vec![7..8, 12..13]);
    assert_eq!(block, [1, 1, 2, 2, 2, 0, 1, 1, 1, 1, 0, 2, 2, 2, 1, 1]);
}

#[test]
fn span_read_mutation_log_is_scoped_to_active_readers() {
    let now = Instant::now();
    let mut flush = FlushState::default();
    submit(&mut flush, 0, &[1, 2], FlushPolicy::Immediate, now);
    let first = flush.begin_span_read();
    submit(&mut flush, 8, &[3, 4], FlushPolicy::Immediate, now);
    let second = flush.begin_span_read();
    submit(&mut flush, 16, &[5, 6], FlushPolicy::Immediate, now);

    assert_eq!(flush.finish_span_read(first), vec![(8, 10), (16, 18)]);
    assert_eq!(flush.finish_span_read(second), vec![(16, 18)]);

    submit(&mut flush, 24, &[7, 8], FlushPolicy::Immediate, now);
    let third = flush.begin_span_read();
    assert!(flush.finish_span_read(third).is_empty());
    assert!(flush.mutation_log.is_empty());
}
