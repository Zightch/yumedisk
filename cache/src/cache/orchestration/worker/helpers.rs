use std::sync::{Arc, Condvar};

impl<R> super::super::super::Cache<R> {
    pub(super) fn notify_runtime_condvars(
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
    ) {
        state_changed.notify_all();
        block_local_changed.notify_all();
        resident_admission_changed.notify_all();
    }
}
