use std::collections::VecDeque;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::SyncSender;
use std::sync::{Condvar, Mutex};
use std::time::Instant;

use super::super::state::{QueuedPreWriteDrain, QueuedTempWrite};
use crate::CacheError;
use crate::pre_write::{PreWriteReservation, PreWriteSnapshot};

pub(crate) type UnitJobReply = SyncSender<Result<(), CacheError>>;
pub(crate) type BlockJobReply = SyncSender<Result<Vec<u8>, CacheError>>;

#[derive(Debug)]
pub(crate) enum WorkerJob {
    SnapshotTempWrite {
        queued: QueuedTempWrite,
        reply: Option<UnitJobReply>,
    },
    DeleteTemp {
        block_index: u64,
    },
    DrainPreWriteToTemp {
        drain: QueuedPreWriteDrain,
        allow_deferred_failure: bool,
        reply: Option<UnitJobReply>,
    },
    LoadRemoteForForegroundRead {
        block_index: u64,
        block_base: u64,
        reply: BlockJobReply,
    },
    LoadRemoteToResident {
        block_index: u64,
        block_base: u64,
        reply: UnitJobReply,
    },
    LoadTempToResident {
        block_index: u64,
        reply: UnitJobReply,
    },
    ReadTempForForeground {
        block_index: u64,
        valid_len: usize,
        reply: BlockJobReply,
    },
    MaterializePreWriteForForegroundRead {
        reservation: PreWriteReservation,
        snapshot: PreWriteSnapshot,
        block_base: u64,
        reply: BlockJobReply,
    },
    FlushTempToRight {
        block_index: u64,
        block_base: u64,
    },
}

#[derive(Debug, Default)]
pub(crate) struct JobRuntime {
    exec_queue: Mutex<VecDeque<QueuedJob>>,
    exec_changed: Condvar,
    send_queue: Mutex<VecDeque<QueuedJob>>,
    send_changed: Condvar,
    stop_requested: AtomicBool,
}

impl JobRuntime {
    pub(crate) fn request_stop(&self) {
        self.stop_requested.store(true, Ordering::Release);
    }
}

#[derive(Debug)]
struct QueuedJob {
    job: WorkerJob,
    queued_at: Instant,
}

#[derive(Debug, Clone, Copy)]
pub(in crate::cache) struct JobQueueDiagnosticSnapshot {
    pub exec_depth: u64,
    pub send_depth: u64,
    pub oldest_exec_age_micros: u64,
    pub oldest_send_age_micros: u64,
}

impl JobRuntime {
    pub(crate) fn push_exec(&self, job: WorkerJob) {
        let mut queue = self.exec_queue.lock().unwrap();
        queue.push_back(QueuedJob {
            job,
            queued_at: Instant::now(),
        });
        drop(queue);
        self.exec_changed.notify_one();
    }

    pub(crate) fn push_send(&self, job: WorkerJob) {
        let mut queue = self.send_queue.lock().unwrap();
        queue.push_back(QueuedJob {
            job,
            queued_at: Instant::now(),
        });
        drop(queue);
        self.send_changed.notify_one();
    }

    pub(crate) fn pop_exec_wait(&self) -> Option<WorkerJob> {
        let mut queue = self.exec_queue.lock().unwrap();
        loop {
            if let Some(job) = queue.pop_front() {
                return Some(job.job);
            }
            if self.stop_requested.load(Ordering::Acquire) {
                return None;
            }
            queue = self.exec_changed.wait(queue).unwrap();
        }
    }

    pub(crate) fn pop_send_wait(&self) -> Option<WorkerJob> {
        let mut queue = self.send_queue.lock().unwrap();
        loop {
            if let Some(job) = queue.pop_front() {
                return Some(job.job);
            }
            if self.stop_requested.load(Ordering::Acquire) {
                return None;
            }
            queue = self.send_changed.wait(queue).unwrap();
        }
    }

    pub(crate) fn notify_all(&self) {
        self.exec_changed.notify_all();
        self.send_changed.notify_all();
    }

    pub(in crate::cache) fn try_diagnostic_snapshot(&self) -> Option<JobQueueDiagnosticSnapshot> {
        let exec = self.exec_queue.try_lock().ok()?;
        let send = self.send_queue.try_lock().ok()?;
        Some(JobQueueDiagnosticSnapshot {
            exec_depth: saturating_u64(exec.len()),
            send_depth: saturating_u64(send.len()),
            oldest_exec_age_micros: oldest_age(&exec),
            oldest_send_age_micros: oldest_age(&send),
        })
    }
}

fn oldest_age(queue: &VecDeque<QueuedJob>) -> u64 {
    queue
        .front()
        .map(|job| u64::try_from(job.queued_at.elapsed().as_micros()).unwrap_or(u64::MAX))
        .unwrap_or(0)
}

fn saturating_u64(value: usize) -> u64 {
    u64::try_from(value).unwrap_or(u64::MAX)
}
