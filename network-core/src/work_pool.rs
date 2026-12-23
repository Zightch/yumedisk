use std::collections::VecDeque;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::thread::JoinHandle;

type Job = Box<dyn FnOnce() + Send + 'static>;

struct PoolState {
    queue: VecDeque<Job>,
    handles: Vec<JoinHandle<()>>,
    stopping: bool,
}

struct PoolShared {
    state: Mutex<PoolState>,
    condvar: Condvar,
}

pub(crate) struct WorkPool {
    shared: Arc<PoolShared>,
    max_workers: usize,
    name_prefix: String,
}

impl WorkPool {
    pub(crate) fn new(max_workers: usize, name_prefix: String) -> Self {
        Self {
            shared: Arc::new(PoolShared {
                state: Mutex::new(PoolState {
                    queue: VecDeque::new(),
                    handles: Vec::new(),
                    stopping: false,
                }),
                condvar: Condvar::new(),
            }),
            max_workers: max_workers.max(1),
            name_prefix,
        }
    }

    pub(crate) fn execute(&self, job: Job) -> bool {
        // Spawn, publish the handle and admit the job under the same lock.
        // Shutdown cannot miss a new worker or leave a job without a worker.
        let mut state = self.shared.state.lock().unwrap_or_else(|e| e.into_inner());
        if state.stopping {
            return false;
        }
        if state.handles.len() < self.max_workers {
            let worker_id = state.handles.len() + 1;
            let shared = Arc::clone(&self.shared);
            match crate::threads::spawn(format!("{}-{worker_id}", self.name_prefix), move || {
                worker_loop(shared)
            }) {
                Ok(handle) => state.handles.push(handle),
                Err(_) if state.handles.is_empty() => return false,
                Err(_) => {} // Existing workers can drain the queue.
            }
        }
        state.queue.push_back(job);
        self.shared.condvar.notify_one();
        true
    }

    pub(crate) fn shutdown(&self) {
        let handles = {
            let mut state = self.shared.state.lock().unwrap_or_else(|e| e.into_inner());
            state.stopping = true;
            self.shared.condvar.notify_all();
            std::mem::take(&mut state.handles)
        };
        let current = std::thread::current().id();
        for handle in handles {
            if handle.thread().id() != current {
                let _ = handle.join();
            }
        }
    }
}

fn worker_loop(shared: Arc<PoolShared>) {
    loop {
        let job = {
            let mut state = shared.state.lock().unwrap_or_else(|e| e.into_inner());
            loop {
                if let Some(job) = state.queue.pop_front() {
                    break Some(job);
                }
                if state.stopping {
                    break None;
                }
                state = shared
                    .condvar
                    .wait(state)
                    .unwrap_or_else(|e| e.into_inner());
            }
        };
        match job {
            Some(job) => job(),
            None => return,
        }
    }
}
