//! Provider-side coordination for requests split across blocks or frames.
use std::sync::{Condvar, Mutex};
use std::time::Instant;

#[derive(Debug, Clone, Copy)]
struct Request {
    id: u64,
    offset: u64,
    length: u64,
    write: bool,
}

impl Request {
    fn conflicts(self, other: Self) -> bool {
        if !(self.write || other.write) || self.length == 0 || other.length == 0 {
            return false;
        }
        if self.offset <= other.offset {
            other.offset - self.offset < self.length
        } else {
            self.offset - other.offset < other.length
        }
    }
}

#[derive(Debug, Default)]
struct Queue {
    next: u64,
    requests: Vec<Request>,
    waiting: usize,
}

/// Share one lock across all handles to a provider. Only overlapping requests
/// with a writer conflict. Register before waiting so new readers cannot jump
/// ahead of an older writer. Never re-enter this lock from a chunk callback.
#[derive(Debug, Default)]
pub struct RangeLock {
    queue: Mutex<Queue>,
    changed: Condvar,
}

impl RangeLock {
    #[must_use]
    pub fn read(&self, offset: u64, length: u64) -> impl Drop + '_ {
        self.acquire(offset, length, false, None).unwrap()
    }

    #[must_use]
    pub fn write(&self, offset: u64, length: u64) -> impl Drop + '_ {
        self.acquire(offset, length, true, None).unwrap()
    }

    /// Wait for earlier writers and exclude later ones during a timed flush.
    pub fn barrier_until(&self, deadline: Instant) -> Option<impl Drop + '_> {
        self.acquire(0, u64::MAX, false, Some(deadline))
    }

    fn acquire(
        &self,
        offset: u64,
        length: u64,
        write: bool,
        deadline: Option<Instant>,
    ) -> Option<Guard<'_>> {
        let mut queue = self.queue.lock().unwrap();
        let id = queue.next;
        queue.next = id.wrapping_add(1);
        let request = Request {
            id,
            offset,
            length,
            write,
        };
        queue.requests.push(request);
        let guard = Guard { lock: self, id };
        while queue
            .requests
            .iter()
            .take_while(|r| r.id != id)
            .any(|r| request.conflicts(*r))
        {
            queue.waiting += 1;
            queue = if let Some(deadline) = deadline {
                let remaining = deadline.saturating_duration_since(Instant::now());
                if remaining.is_zero() {
                    queue.waiting -= 1;
                    drop(queue);
                    return None;
                }
                self.changed.wait_timeout(queue, remaining).unwrap().0
            } else {
                self.changed.wait(queue).unwrap()
            };
            queue.waiting -= 1;
        }
        Some(guard)
    }
}

struct Guard<'a> {
    lock: &'a RangeLock,
    id: u64,
}

impl Drop for Guard<'_> {
    fn drop(&mut self) {
        let mut queue = self.lock.queue.lock().unwrap();
        let index = queue.requests.iter().position(|r| r.id == self.id).unwrap();
        queue.requests.remove(index);
        if queue.waiting != 0 {
            drop(queue);
            self.lock.changed.notify_all();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::mpsc;
    use std::time::Duration;

    #[test]
    fn timed_out_barrier_does_not_block_later_writes() {
        let ranges = RangeLock::default();
        let writer = ranges.write(1, 1);
        assert!(ranges.barrier_until(Instant::now()).is_none());
        drop(writer);
        assert!(ranges.queue.lock().unwrap().requests.is_empty());
        let _reader = ranges.read(0, 10);
        assert!(ranges.barrier_until(Instant::now()).is_some());
    }

    #[test]
    fn only_conflicting_ranges_wait_and_unwind_releases_the_guard() {
        let ranges = RangeLock::default();
        let held = ranges.read(4, 8);
        let shared = ranges.read(8, 1);
        let (tx, rx) = mpsc::channel();
        std::thread::scope(|scope| {
            let writer = scope.spawn(|| {
                let _guard = ranges.write(11, 65537);
                tx.send(()).unwrap();
            });
            let deadline = std::time::Instant::now() + Duration::from_secs(2);
            while ranges.queue.lock().unwrap().waiting == 0 {
                assert!(std::time::Instant::now() < deadline);
                std::thread::yield_now();
            }
            let _adjacent = ranges.write(65548, 1);
            let _before = ranges.write(0, 4);
            assert!(rx.try_recv().is_err());
            drop(held);
            rx.recv_timeout(Duration::from_secs(2)).unwrap();
            writer.join().unwrap();
        });
        drop(shared);
        assert!(
            std::panic::catch_unwind(|| {
                let _guard = ranges.write(0, u64::MAX);
                panic!("provider failed");
            })
            .is_err()
        );
        assert!(ranges.queue.lock().unwrap().requests.is_empty());
    }
}
