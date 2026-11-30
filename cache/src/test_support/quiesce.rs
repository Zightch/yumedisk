use std::thread;
use std::time::{Duration, Instant};

use crate::{AtIo, Cache};

use super::{CacheSnapshot, LoadStateSnapshot, TestAtIo};

const POLL_INTERVAL: Duration = Duration::from_millis(10);

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct QuiesceTimeout {
    pub last_snapshot: CacheSnapshot,
    pub in_flight_right_io: usize,
}

pub fn wait_until<F>(timeout: Duration, mut predicate: F)
where
    F: FnMut() -> bool,
{
    let deadline = Instant::now() + timeout;
    while Instant::now() < deadline {
        if predicate() {
            return;
        }
        thread::sleep(POLL_INTERVAL);
    }

    assert!(predicate(), "condition not reached within {timeout:?}");
}

pub fn wait_for_quiesce<R>(
    cache: &Cache<R>,
    timeout: Duration,
) -> Result<CacheSnapshot, QuiesceTimeout>
where
    R: AtIo + TestAtIo + 'static,
{
    let deadline = Instant::now() + timeout;
    loop {
        let snapshot = cache.debug_snapshot();
        let in_flight_right_io = cache.right().in_flight_count();
        if snapshot.is_quiescent() && in_flight_right_io == 0 {
            return Ok(snapshot);
        }
        if Instant::now() >= deadline {
            return Err(QuiesceTimeout {
                last_snapshot: snapshot,
                in_flight_right_io,
            });
        }
        thread::sleep(POLL_INTERVAL);
    }
}

impl CacheSnapshot {
    pub fn is_quiescent(&self) -> bool {
        if self.stop_requested || !self.pre_write.is_empty() || !self.flush_ranges.is_empty() {
            return false;
        }

        self.resident.blocks.iter().all(|block| {
            block.load_state == LoadStateSnapshot::Ready
                && block.dirty_ranges.is_empty()
                && block.pending_patch_count == 0
        })
    }
}
