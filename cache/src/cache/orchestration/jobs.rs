use std::collections::VecDeque;
use std::sync::mpsc::SyncSender;
use std::sync::{Condvar, Mutex};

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
    exec_queue: Mutex<VecDeque<WorkerJob>>,
    exec_changed: Condvar,
    send_queue: Mutex<VecDeque<WorkerJob>>,
    send_changed: Condvar,
}

impl JobRuntime {
    pub(crate) fn push_exec(&self, job: WorkerJob) {
        let mut queue = self.exec_queue.lock().unwrap();
        queue.push_back(job);
        drop(queue);
        self.exec_changed.notify_one();
    }

    pub(crate) fn push_send(&self, job: WorkerJob) {
        let mut queue = self.send_queue.lock().unwrap();
        queue.push_back(job);
        drop(queue);
        self.send_changed.notify_one();
    }

    pub(crate) fn pop_exec_wait<F>(&self, should_stop: F) -> Option<WorkerJob>
    where
        F: Fn() -> bool,
    {
        let mut queue = self.exec_queue.lock().unwrap();
        loop {
            if let Some(job) = queue.pop_front() {
                return Some(job);
            }
            if should_stop() {
                return None;
            }
            queue = self.exec_changed.wait(queue).unwrap();
        }
    }

    pub(crate) fn pop_send_wait<F>(&self, should_stop: F) -> Option<WorkerJob>
    where
        F: Fn() -> bool,
    {
        let mut queue = self.send_queue.lock().unwrap();
        loop {
            if let Some(job) = queue.pop_front() {
                return Some(job);
            }
            if should_stop() {
                return None;
            }
            queue = self.send_changed.wait(queue).unwrap();
        }
    }

    pub(crate) fn notify_all(&self) {
        self.exec_changed.notify_all();
        self.send_changed.notify_all();
    }
}
