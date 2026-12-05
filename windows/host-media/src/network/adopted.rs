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
use std::time::Instant;

use cache::NETWORK_QUIESCE_TIMEOUT as CACHE_QUIESCE_TIMEOUT;

use super::media::NetworkMediaInner;

/* 同步顺序闸门。安全删除严格分两步：先把 cache 脏块 flush 到远端并等待
   clean，之后才允许直写接管记录。adopted worker 与 drain_for_release 共用
   这把闸门，因此 staging 直写不可能插到 cache flush 前面。
   worker 用无超时的 lock；drain 用带 deadline 的 lock_until，避免 Drop 被
   卡在远端写上的 worker 无限阻塞。 */
pub(super) struct SyncGate {
    state: Mutex<SyncGateState>,
    changed: Condvar,
}

#[derive(Default)]
struct SyncGateState {
    held: bool,
}

pub(super) struct SyncGateGuard<'a> {
    gate: &'a SyncGate,
}

impl SyncGate {
    pub(super) fn new() -> Self {
        Self {
            state: Mutex::new(SyncGateState::default()),
            changed: Condvar::new(),
        }
    }

    pub(super) fn lock(&self) -> SyncGateGuard<'_> {
        let mut state = self.state.lock().expect("sync gate poisoned");
        while state.held {
            state = self.changed.wait(state).expect("sync gate poisoned");
        }
        state.held = true;
        SyncGateGuard { gate: self }
    }

    pub(super) fn lock_until(&self, deadline: Instant) -> Option<SyncGateGuard<'_>> {
        let mut state = self.state.lock().expect("sync gate poisoned");
        loop {
            if !state.held {
                state.held = true;
                return Some(SyncGateGuard { gate: self });
            }
            let remaining = deadline.saturating_duration_since(Instant::now());
            if remaining.is_zero() {
                return None;
            }
            let (guard, _) = self
                .changed
                .wait_timeout(state, remaining)
                .expect("sync gate poisoned");
            state = guard;
        }
    }
}

impl Drop for SyncGateGuard<'_> {
    fn drop(&mut self) {
        let mut state = self.gate.state.lock().expect("sync gate poisoned");
        state.held = false;
        self.gate.changed.notify_all();
    }
}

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
        if count == 0 {
            return;
        }
        {
            let mut queue = self.state.queue.lock().expect("adopted queue poisoned");
            queue.extend(writes);
            /* 在队列锁内增加 pending：worker 可以立刻取走刚入队的记录，
               若先释放锁再计数，worker 的成功回收可能把 pending 减到负数。 */
            self.state.pending.fetch_add(count, Ordering::AcqRel);
        }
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
        if inner.discard_requested() {
            /* 用户选择停止/丢弃：不再写任何 staging，剩余记录随介质一起丢弃。 */
            return;
        }
        /* 顺序闸门内先确认 cache 已经 clean，再直写 staging。flush 失败就
           把记录放回队首，保持顺序并留下 pending，稍后重试。 */
        let guard = inner.sync_gate.lock();
        if !inner.flush_cache_for_sync(CACHE_QUIESCE_TIMEOUT) {
            drop(guard);
            let mut queue = state.queue.lock().expect("adopted queue poisoned");
            queue.push_front((offset, data));
            drop(queue);
            thread::sleep(Duration::from_millis(500));
            continue;
        }
        match inner.write_adopted_direct(offset, &data) {
            Ok(()) => {
                state.pending.fetch_sub(1, Ordering::AcqRel);
                state.changed.notify_all();
            }
            Err(_) => {
                /* 会话还没恢复：放回队首，等下一次唤醒重试，数据不丢。 */
                drop(guard);
                let mut queue = state.queue.lock().expect("adopted queue poisoned");
                queue.push_front((offset, data));
                drop(queue);
                thread::sleep(Duration::from_millis(500));
            }
        }
    }
}
