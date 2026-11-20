use std::collections::VecDeque;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::Weak;
use std::thread;
use std::time::Duration;

use super::media::NetworkMediaInner;

/* 接管缓冲。只保存“已 ack、未提交”的记录；worker 逐条写回 media。
   与 cache 的脏块各自独立：cache_busy() 不看这里，adopted_count() 也不看 cache。 */
pub(super) struct AdoptedQueue {
    state: Arc<AdoptedQueueState>,
    thread: Mutex<Option<thread::JoinHandle<()>>>,
}

struct AdoptedQueueState {
    queue: Mutex<VecDeque<(u64, Vec<u8>)>>,
    changed: Condvar,
    stop: AtomicBool,
    pending: AtomicUsize,
}

impl AdoptedQueue {
    pub(super) fn new() -> Self {
        Self {
            state: Arc::new(AdoptedQueueState {
                queue: Mutex::new(VecDeque::new()),
                changed: Condvar::new(),
                stop: AtomicBool::new(false),
                pending: AtomicUsize::new(0),
            }),
            thread: Mutex::new(None),
        }
    }

    pub(super) fn pending(&self) -> usize {
        self.state.pending.load(Ordering::Acquire)
    }

    pub(super) fn enqueue(&self, writes: Vec<(u64, Vec<u8>)>, weak: Weak<NetworkMediaInner>) {
        let count = writes.len();
        {
            let mut queue = self.state.queue.lock().expect("adopted queue poisoned");
            queue.extend(writes);
        }
        if count == 0 {
            return;
        }
        self.state.pending.fetch_add(count, Ordering::AcqRel);
        self.state.changed.notify_all();
        self.ensure_worker(weak);
    }

    fn ensure_worker(&self, weak: Weak<NetworkMediaInner>) {
        let mut slot = self.thread.lock().expect("adopted worker poisoned");
        if slot.is_some() {
            return;
        }
        let state = Arc::clone(&self.state);
        *slot = Some(thread::spawn(move || run_adopted_worker(state, weak)));
    }

    pub(super) fn shutdown(&self) {
        self.state.stop.store(true, Ordering::Release);
        self.state.changed.notify_all();
    }
}

/* worker 只持有 Weak：媒体 Drop 时强引用归零，worker 在下一轮 upgrade 失败后退出。
   等待期间不持有 Inner（只拿队列的 Arc），否则 Drop 永远不会发生。 */
fn run_adopted_worker(state: Arc<AdoptedQueueState>, weak: Weak<NetworkMediaInner>) {
    loop {
        let item = {
            let mut queue = state.queue.lock().expect("adopted queue poisoned");
            loop {
                if state.stop.load(Ordering::Acquire) && queue.is_empty() {
                    return;
                }
                if let Some(item) = queue.pop_front() {
                    break Some(item);
                }
                let (guard, _) = state
                    .changed
                    .wait_timeout(queue, Duration::from_millis(500))
                    .expect("adopted queue poisoned");
                queue = guard;
            }
        };

        let Some((offset, data)) = item else {
            return;
        };
        let Some(inner) = weak.upgrade() else {
            return;
        };
        match inner.write_locked(offset, &data) {
            Ok(()) => {
                state.pending.fetch_sub(1, Ordering::AcqRel);
                state.changed.notify_all();
            }
            Err(_) => {
                /* 会话还没恢复：放回队首，等下一次唤醒重试，数据不丢。 */
                let mut queue = state.queue.lock().expect("adopted queue poisoned");
                queue.push_front((offset, data));
                drop(queue);
                thread::sleep(Duration::from_millis(500));
            }
        }
    }
}
