use super::{Runtime, state::CacheRuntimeState};
use crate::flush::Submission;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::WaitKind;
use std::sync::MutexGuard;

#[derive(Clone, Copy)]
pub(super) enum WaitReason {
    RemoteLoad,
    ResidentAdmission,
}

impl<R> Runtime<R> {
    pub(super) fn notify_waiters(&self) {
        self.state_changed.notify_all();
        self.resident_changed.notify_all();
    }
    /// 受阻只等待一次，随后重走完整裁决：等待期间块可能被安装、淘汰或改写。
    pub(super) fn finish_submission<'a>(
        &self,
        mut state: MutexGuard<'a, CacheRuntimeState>,
        result: Submission,
    ) -> MutexGuard<'a, CacheRuntimeState> {
        if result == Submission::Capacity {
            state.flush.begin_capacity_wait();
        }
        self.producer_changed.notify_one();
        if result != Submission::Accepted {
            state = self.state_changed.wait(state).unwrap();
            if result == Submission::Capacity {
                state.flush.end_capacity_wait();
            }
        }
        state
    }

    pub(super) fn wait_for_state<'a>(
        &self,
        state: MutexGuard<'a, CacheRuntimeState>,
        _reason: WaitReason,
    ) -> MutexGuard<'a, CacheRuntimeState> {
        #[cfg(any(test, feature = "test-hooks"))]
        let start = std::time::Instant::now();
        let state = self.resident_changed.wait(state).unwrap();
        #[cfg(any(test, feature = "test-hooks"))]
        self.waits.record(
            match _reason {
                WaitReason::RemoteLoad => WaitKind::BlockLocal,
                WaitReason::ResidentAdmission => WaitKind::ResidentAdmission,
            },
            start.elapsed(),
        );
        state
    }
}
