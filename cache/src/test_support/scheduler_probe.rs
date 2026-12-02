//! 调度器探针（仅测试构建）。
//!
//! 远端写被阻塞时，调度器和 `flush_and_wait` 等待者如果互相唤醒，会在没有
//! 任何状态进展的情况下持续扫描。这里给调度器与等待者的扫描/唤醒打点，让
//! 测试可以按“计数”而不是按 CPU 时间或绝对时间阈值断言没有空转。
//!
//! 探针按 `producer_changed` 条件变量的地址注册，因此并行运行的其他缓存
//! 实例不会污染本测试的计数。

use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Condvar, Mutex};

#[derive(Default)]
struct Counters {
    scans: AtomicUsize,
    notifications: AtomicUsize,
}

static COUNTERS: Mutex<Vec<(usize, Arc<Counters>)>> = Mutex::new(Vec::new());

fn registry() -> std::sync::MutexGuard<'static, Vec<(usize, Arc<Counters>)>> {
    COUNTERS
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner())
}

fn key_of(producer_changed: &Arc<Condvar>) -> usize {
    Arc::as_ptr(producer_changed) as usize
}

fn record(producer_changed: &Arc<Condvar>, update: impl FnOnce(&Counters)) {
    let key = key_of(producer_changed);
    let registry = registry();
    if let Some((_, counters)) = registry.iter().find(|(registered, _)| *registered == key) {
        update(counters);
    }
}

/// 调度器完成一次 producer scan 时调用。
pub(crate) fn record_scan(producer_changed: &Arc<Condvar>) {
    record(producer_changed, |counters| {
        counters.scans.fetch_add(1, Ordering::Relaxed);
    });
}

/// 调度器或等待者唤醒运行时条件变量时调用。
pub(crate) fn record_notification(producer_changed: &Arc<Condvar>) {
    record(producer_changed, |counters| {
        counters.notifications.fetch_add(1, Ordering::Relaxed);
    });
}

/// 测试侧持有的探针句柄；drop 时自动注销。
pub struct SchedulerProbe {
    key: usize,
    counters: Arc<Counters>,
}

impl SchedulerProbe {
    /// 为某个缓存的 `producer_changed` 条件变量注册探针。
    pub fn register(producer_changed: &Arc<Condvar>) -> Self {
        let key = key_of(producer_changed);
        let counters = Arc::new(Counters::default());
        registry().push((key, Arc::clone(&counters)));
        Self { key, counters }
    }

    pub fn scan_count(&self) -> usize {
        self.counters.scans.load(Ordering::Relaxed)
    }

    pub fn notification_count(&self) -> usize {
        self.counters.notifications.load(Ordering::Relaxed)
    }
}

impl Drop for SchedulerProbe {
    fn drop(&mut self) {
        registry().retain(|(registered, _)| *registered != self.key);
    }
}
