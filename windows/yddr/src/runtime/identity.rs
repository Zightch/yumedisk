use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;

static NEXT_RUNTIME_ID: AtomicU64 = AtomicU64::new(1);

pub(crate) fn next_runtime_id() -> u64 {
    loop {
        let id = NEXT_RUNTIME_ID.fetch_add(1, Ordering::Relaxed);
        if id != 0 {
            return id;
        }
    }
}
