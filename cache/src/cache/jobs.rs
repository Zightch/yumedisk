use std::collections::VecDeque;
use std::sync::mpsc::SyncSender;
use std::sync::{Condvar, Mutex};
use std::time::Instant;

use crate::CacheError;
use crate::flush::FlushRange;

pub(crate) type BlockJobReply = SyncSender<Result<Vec<u8>, CacheError>>;

#[derive(Debug)]
pub(crate) enum ReadJob {
    Remote {
        block_index: u64,
        block_base: u64,
        read_len: usize,
        reply: BlockJobReply,
    },
    Flush {
        block_index: u64,
        reply: BlockJobReply,
    },
}

#[derive(Debug, Default)]
pub(crate) struct JobRuntime {
    pub(super) exec: JobQueue<ReadJob>,
    pub(super) send: JobQueue<FlushRange>,
}

impl JobRuntime {
    pub(super) fn stop(&self) {
        self.exec.stop();
        self.send.stop();
    }
}

// 停止与队列为空是同一个等待谓词，必须和 wait 使用同一把锁。
#[derive(Debug)]
struct QueueState<T> {
    pending: VecDeque<(Instant, T)>,
    stopped: bool,
}

#[derive(Debug)]
pub(super) struct JobQueue<T> {
    state: Mutex<QueueState<T>>,
    changed: Condvar,
}

impl<T> Default for JobQueue<T> {
    fn default() -> Self {
        Self {
            state: Mutex::new(QueueState {
                pending: VecDeque::new(),
                stopped: false,
            }),
            changed: Condvar::new(),
        }
    }
}

impl<T> JobQueue<T> {
    pub(super) fn push(&self, job: T) {
        let mut state = self.state.lock().unwrap();
        // Cache 独占销毁；stop 前已在主状态锁内停止唯一后台生产者。
        debug_assert!(!state.stopped);
        state.pending.push_back((Instant::now(), job));
        self.changed.notify_one();
    }

    pub(super) fn pop(&self) -> Option<T> {
        let state = self.state.lock().unwrap();
        let mut state = self
            .changed
            .wait_while(state, |s| s.pending.is_empty() && !s.stopped)
            .unwrap();
        state.pending.pop_front().map(|(_, job)| job)
    }

    fn stop(&self) {
        let mut state = self.state.lock().unwrap_or_else(|err| err.into_inner());
        state.stopped = true;
        self.changed.notify_all();
    }

    pub(super) fn try_snapshot(&self) -> Option<(u64, u64)> {
        let state = self.state.try_lock().ok()?;
        let age = state.pending.front().map_or(0, |(queued, _)| {
            u64::try_from(queued.elapsed().as_micros()).unwrap_or(u64::MAX)
        });
        Some((state.pending.len() as u64, age))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::{Arc, Barrier, mpsc};
    use std::thread;
    use std::time::Duration;

    #[test]
    fn stop_drains_published_jobs_then_ends_waits() {
        let queue = JobQueue::default();
        queue.push(1);
        queue.push(2);
        queue.stop();
        assert_eq!(queue.pop(), Some(1));
        assert_eq!(queue.pop(), Some(2));
        assert_eq!(queue.pop(), None);
    }

    #[test]
    fn stop_racing_empty_wait_releases_all_consumers() {
        for _ in 0..32 {
            let queue = Arc::new(JobQueue::<()>::default());
            let start = Arc::new(Barrier::new(5));
            let (tx, rx) = mpsc::channel();
            let workers: Vec<_> = (0..4)
                .map(|_| {
                    let (queue, start, tx) = (queue.clone(), start.clone(), tx.clone());
                    thread::spawn(move || {
                        start.wait();
                        tx.send(queue.pop()).unwrap();
                    })
                })
                .collect();
            start.wait();
            queue.stop();
            for worker in workers {
                assert_eq!(rx.recv_timeout(Duration::from_secs(2)).unwrap(), None);
                worker.join().unwrap();
            }
        }
    }
}
