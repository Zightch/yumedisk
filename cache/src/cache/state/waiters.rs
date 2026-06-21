use crate::CacheError;

#[derive(Debug, Default)]
pub(crate) struct Waiters {
    pub(crate) foreground_dirty_eviction_waiters: usize,
}

impl Waiters {
    pub(super) fn has_foreground_dirty_eviction_waiters(&self) -> bool {
        self.foreground_dirty_eviction_waiters > 0
    }

    pub(super) fn begin_foreground_dirty_eviction_waiter(&mut self) {
        self.foreground_dirty_eviction_waiters += 1;
    }

    pub(super) fn release_foreground_dirty_eviction_waiter(&mut self) -> Result<(), CacheError> {
        if self.foreground_dirty_eviction_waiters == 0 {
            return Err(CacheError::InvariantViolation(
                "foreground dirty eviction waiter count underflow",
            ));
        }

        self.foreground_dirty_eviction_waiters -= 1;
        Ok(())
    }

    pub(super) fn is_quiescent(&self) -> bool {
        self.foreground_dirty_eviction_waiters == 0
    }
}
