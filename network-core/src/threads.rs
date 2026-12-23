use std::io;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::thread;
use std::thread::JoinHandle;

static ACTIVE: AtomicUsize = AtomicUsize::new(0);

struct ActiveGuard;

impl Drop for ActiveGuard {
    fn drop(&mut self) {
        ACTIVE.fetch_sub(1, Ordering::AcqRel);
    }
}

pub(crate) fn spawn<F>(name: String, work: F) -> io::Result<JoinHandle<()>>
where
    F: FnOnce() + Send + 'static,
{
    ACTIVE.fetch_add(1, Ordering::AcqRel);
    match thread::Builder::new().name(name).spawn(move || {
        let _guard = ActiveGuard;
        work();
    }) {
        Ok(handle) => Ok(handle),
        Err(error) => {
            ACTIVE.fetch_sub(1, Ordering::AcqRel);
            Err(error)
        }
    }
}

#[cfg(feature = "test-support")]
pub(crate) fn active_count() -> usize {
    ACTIVE.load(Ordering::Acquire)
}
