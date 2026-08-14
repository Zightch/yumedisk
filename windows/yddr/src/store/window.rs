use std::collections::VecDeque;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct ClosedShard {
    pub index: u32,
    pub bytes: u64,
    pub chunks: u64,
    pub events: u64,
    pub first_ticks: u64,
    pub last_ticks: u64,
    pub protected: bool,
}

#[derive(Debug)]
pub(crate) struct SlidingWindow {
    duration_ticks: u64,
    shards: VecDeque<ClosedShard>,
}

impl SlidingWindow {
    pub(crate) fn new(duration_ticks: u64) -> Self {
        debug_assert!(duration_ticks != 0);
        Self {
            duration_ticks,
            shards: VecDeque::new(),
        }
    }

    pub(crate) fn close_shard(&mut self, shard: ClosedShard) {
        self.shards.push_back(shard);
    }

    pub(crate) fn evict_expired(&mut self, newest_ticks: u64) -> Vec<ClosedShard> {
        if newest_ticks == 0 {
            return Vec::new();
        }
        let cutoff = newest_ticks.saturating_sub(self.duration_ticks);
        self.evict_while(|shard| shard.last_ticks != 0 && shard.last_ticks < cutoff)
    }

    pub(crate) fn evict_for_capacity(
        &mut self,
        retained_bytes: u64,
        incoming_bytes: u64,
        limit: u64,
    ) -> Vec<ClosedShard> {
        let mut remaining = retained_bytes;
        let mut evicted = Vec::new();
        while remaining.saturating_add(incoming_bytes) > limit {
            let Some(front) = self.shards.front() else {
                break;
            };
            if front.protected {
                break;
            }
            let shard = self.shards.pop_front().expect("front was present");
            remaining = remaining.saturating_sub(shard.bytes);
            evicted.push(shard);
        }
        evicted
    }

    pub(crate) fn release_protection(&mut self) {
        for shard in &mut self.shards {
            shard.protected = false;
        }
    }

    pub(crate) fn coverage(&self) -> (u64, u64) {
        let start = self
            .shards
            .iter()
            .filter_map(|shard| (shard.first_ticks != 0).then_some(shard.first_ticks))
            .min()
            .unwrap_or(0);
        let end = self
            .shards
            .iter()
            .map(|shard| shard.last_ticks)
            .max()
            .unwrap_or(0);
        (start, end)
    }

    fn evict_while(&mut self, predicate: impl Fn(&ClosedShard) -> bool) -> Vec<ClosedShard> {
        let mut evicted = Vec::new();
        while self
            .shards
            .front()
            .is_some_and(|shard| !shard.protected && predicate(shard))
        {
            evicted.push(self.shards.pop_front().expect("front was present"));
        }
        evicted
    }
}

#[cfg(test)]
mod tests {
    use super::ClosedShard;
    use super::SlidingWindow;

    #[test]
    fn time_window_evicts_only_expired_closed_normal_shards() {
        let mut window = SlidingWindow::new(300);
        window.close_shard(shard(1, 100, 100, false));
        window.close_shard(shard(2, 100, 250, false));
        window.close_shard(shard(3, 100, 450, false));

        assert_eq!(window.evict_expired(500), vec![shard(1, 100, 100, false)]);
        assert!(window.evict_expired(500).is_empty());
    }

    #[test]
    fn protected_shard_is_a_hard_eviction_boundary() {
        let mut window = SlidingWindow::new(100);
        window.close_shard(shard(1, 100, 10, true));
        window.close_shard(shard(2, 100, 20, false));

        assert!(window.evict_expired(1_000).is_empty());
        assert!(window.evict_for_capacity(200, 100, 100).is_empty());
    }

    #[test]
    fn capacity_window_reclaims_oldest_normal_shards_until_the_write_fits() {
        let mut window = SlidingWindow::new(300);
        window.close_shard(shard(1, 100, 100, false));
        window.close_shard(shard(2, 100, 200, false));
        window.close_shard(shard(3, 100, 300, false));

        assert_eq!(
            window.evict_for_capacity(350, 100, 250),
            vec![shard(1, 100, 100, false), shard(2, 100, 200, false)]
        );
    }

    const fn shard(index: u32, bytes: u64, last_ticks: u64, protected: bool) -> ClosedShard {
        ClosedShard {
            index,
            bytes,
            chunks: 1,
            events: 1,
            first_ticks: last_ticks,
            last_ticks,
            protected,
        }
    }
}
