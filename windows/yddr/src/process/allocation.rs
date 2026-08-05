use std::sync::Arc;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;

#[derive(Clone, Default)]
pub struct AllocationSampler {
    counters: Arc<AllocationCounters>,
}

#[derive(Default)]
struct AllocationCounters {
    allocations: AtomicU64,
    frees: AtomicU64,
    allocated_bytes: AtomicU64,
    freed_bytes: AtomicU64,
    live_bytes: AtomicU64,
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct AllocationSample {
    pub allocations: u64,
    pub frees: u64,
    pub allocated_bytes: u64,
    pub freed_bytes: u64,
    pub live_bytes: u64,
}

impl AllocationSampler {
    pub fn record_sampled_allocation(&self, bytes: u64) {
        self.counters.allocations.fetch_add(1, Ordering::Relaxed);
        self.counters
            .allocated_bytes
            .fetch_add(bytes, Ordering::Relaxed);
        saturating_add(&self.counters.live_bytes, bytes);
    }

    pub fn record_sampled_free(&self, bytes: u64) {
        self.counters.frees.fetch_add(1, Ordering::Relaxed);
        self.counters
            .freed_bytes
            .fetch_add(bytes, Ordering::Relaxed);
        let _ = self.counters.live_bytes.fetch_update(
            Ordering::Relaxed,
            Ordering::Relaxed,
            |current| Some(current.saturating_sub(bytes)),
        );
    }

    pub fn snapshot(&self) -> AllocationSample {
        AllocationSample {
            allocations: self.counters.allocations.load(Ordering::Relaxed),
            frees: self.counters.frees.load(Ordering::Relaxed),
            allocated_bytes: self.counters.allocated_bytes.load(Ordering::Relaxed),
            freed_bytes: self.counters.freed_bytes.load(Ordering::Relaxed),
            live_bytes: self.counters.live_bytes.load(Ordering::Relaxed),
        }
    }
}

fn saturating_add(target: &AtomicU64, value: u64) {
    let _ = target.fetch_update(Ordering::Relaxed, Ordering::Relaxed, |current| {
        Some(current.saturating_add(value))
    });
}

#[cfg(test)]
mod tests {
    use super::AllocationSample;
    use super::AllocationSampler;

    #[test]
    fn cooperative_allocation_sampling_is_saturating_and_snapshot_based() {
        let sampler = AllocationSampler::default();
        sampler.record_sampled_allocation(100);
        sampler.record_sampled_allocation(60);
        sampler.record_sampled_free(40);
        sampler.record_sampled_free(500);
        assert_eq!(
            sampler.snapshot(),
            AllocationSample {
                allocations: 2,
                frees: 2,
                allocated_bytes: 160,
                freed_bytes: 540,
                live_bytes: 0,
            }
        );
    }
}
