use std::sync::MutexGuard;
use std::sync::mpsc::{Receiver, sync_channel};
#[cfg(any(test, feature = "test-hooks"))]
use std::time::Instant;

use super::super::Cache;
use super::super::state::{
    CacheRuntimeState, ReadBlockAction, SnapshotTempWriteMode, TempBudgetWaitReason,
    TempWriteReservation, WaitReason, WriteBlockAction,
};
use super::WorkerJob;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::WaitKind;
use crate::touched::TouchedBlock;
use crate::{AtIo, CacheError};

impl<R: AtIo + 'static> Cache<R> {
    pub(in crate::cache) fn read_touched_block(
        &self,
        touched: &TouchedBlock,
        buffer: &mut [u8],
        valid_len: usize,
    ) -> Result<(), CacheError> {
        let mut waiting_for_temp_slot = false;
        loop {
            let mut state = self.state.lock().unwrap();
            if state.stop_requested {
                Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                return Err(CacheError::Stopped);
            }
            let action = match self.plan_read_touched_block(&mut state, touched, buffer, valid_len)
            {
                Ok(action) => action,
                Err(error) => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    return Err(error);
                }
            };

            match action {
                ReadBlockAction::Copied => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    return Ok(());
                }
                ReadBlockAction::WriteDirtyVictimSnapshot(reservation) => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    self.enqueue_dirty_victim_snapshot(reservation)?;
                }
                ReadBlockAction::Wait(reason) => {
                    self.wait_for_state_change(state, &mut waiting_for_temp_slot, reason)?;
                }
                ReadBlockAction::LoadRemote {
                    block_index,
                    block_base,
                } => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    let loaded_block = self.enqueue_remote_read(block_index, block_base)?;
                    touched.copy_from_block(&loaded_block, buffer)?;
                    return Ok(());
                }
                ReadBlockAction::LoadTemp { block_index } => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    let loaded_block = self.enqueue_temp_read(block_index, valid_len)?;
                    touched.copy_from_block(&loaded_block, buffer)?;
                    return Ok(());
                }
                ReadBlockAction::MaterializePreWrite {
                    reservation,
                    snapshot,
                } => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    let loaded_block = self.enqueue_pre_write_materialize_read(
                        touched.block_base,
                        reservation,
                        snapshot,
                    )?;
                    touched.copy_from_block(&loaded_block, buffer)?;
                    return Ok(());
                }
            }
        }
    }

    pub(in crate::cache) fn write_touched_block(
        &self,
        touched: &TouchedBlock,
        data: &[u8],
        valid_len: usize,
    ) -> Result<(), CacheError> {
        let mut waiting_for_temp_slot = false;
        loop {
            let mut state = self.state.lock().unwrap();
            if state.stop_requested {
                Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                return Err(CacheError::Stopped);
            }
            let action = match self.plan_write_touched_block(&mut state, touched, data, valid_len) {
                Ok(action) => action,
                Err(error) => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    return Err(error);
                }
            };

            match action {
                WriteBlockAction::Patched => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    return Ok(());
                }
                WriteBlockAction::WriteDirtyVictimSnapshot(reservation) => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    self.enqueue_dirty_victim_snapshot(reservation)?;
                }
                WriteBlockAction::Wait(reason) => {
                    self.wait_for_state_change(state, &mut waiting_for_temp_slot, reason)?;
                }
                WriteBlockAction::LoadRemote {
                    block_index,
                    block_base,
                } => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    self.enqueue_remote_load(block_index, block_base)?;
                    return Ok(());
                }
                WriteBlockAction::LoadTempForInstall { block_index } => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    self.enqueue_temp_install(block_index)?;
                    let mut state = self.state.lock().unwrap();
                    Self::record_resident_hit_locked(&mut state, block_index)?;
                    drop(state);
                    self.notify_runtime_waiters();
                    return Ok(());
                }
                WriteBlockAction::PreWritePatched => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    self.notify_runtime_waiters();
                    return Ok(());
                }
                WriteBlockAction::PromotePreWriteToTemp {
                    reservation,
                    snapshot,
                } => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    self.enqueue_pre_write_drain(reservation, snapshot, true)?;
                    return Ok(());
                }
                WriteBlockAction::DrainOldestPreWriteAndRetry {
                    reservation,
                    snapshot,
                } => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    self.enqueue_pre_write_drain(reservation, snapshot, false)?;
                    continue;
                }
            }
        }
    }

    fn wait_for_state_change(
        &self,
        mut state: MutexGuard<'_, CacheRuntimeState>,
        waiting_for_temp_slot: &mut bool,
        reason: WaitReason,
    ) -> Result<(), CacheError> {
        match reason {
            WaitReason::TempBudget(TempBudgetWaitReason::DirtyEvictionSlotsFull) => {
                if !*waiting_for_temp_slot {
                    state.begin_foreground_dirty_eviction_waiter();
                    *waiting_for_temp_slot = true;
                }
            }
            WaitReason::BlockLocal(_) | WaitReason::ResidentAdmission(_) => {
                Self::release_foreground_dirty_waiter(&mut state, waiting_for_temp_slot)?;
            }
        }

        #[cfg(any(test, feature = "test-hooks"))]
        let wait_started_at = Instant::now();
        state = match reason {
            WaitReason::TempBudget(TempBudgetWaitReason::DirtyEvictionSlotsFull) => {
                self.temp_budget_changed.wait(state).unwrap()
            }
            WaitReason::BlockLocal(_) => self.block_local_changed.wait(state).unwrap(),
            WaitReason::ResidentAdmission(_) => {
                self.resident_admission_changed.wait(state).unwrap()
            }
        };
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps.waits().record(
            match reason {
                WaitReason::TempBudget(TempBudgetWaitReason::DirtyEvictionSlotsFull) => {
                    WaitKind::TempSlot
                }
                WaitReason::BlockLocal(_) => WaitKind::BlockLocal,
                WaitReason::ResidentAdmission(_) => WaitKind::ResidentAdmission,
            },
            wait_started_at.elapsed(),
        );
        if state.stop_requested {
            Self::release_foreground_dirty_waiter(&mut state, waiting_for_temp_slot)?;
            return Err(CacheError::Stopped);
        }

        Ok(())
    }

    fn release_foreground_dirty_waiter(
        state: &mut CacheRuntimeState,
        waiting_for_temp_slot: &mut bool,
    ) -> Result<(), CacheError> {
        if !*waiting_for_temp_slot {
            return Ok(());
        }
        state.release_foreground_dirty_eviction_waiter()?;
        *waiting_for_temp_slot = false;
        Ok(())
    }

    fn enqueue_dirty_victim_snapshot(
        &self,
        reservation: TempWriteReservation,
    ) -> Result<(), CacheError> {
        let (reply, receiver) = sync_channel(1);
        self.jobs.push_exec(WorkerJob::SnapshotTempWrite {
            queued: super::super::state::QueuedTempWrite {
                reservation,
                mode: SnapshotTempWriteMode::ForegroundDirtyVictimEvict,
            },
            reply: Some(reply),
        });
        Self::recv_unit_reply(receiver)
    }

    fn enqueue_remote_load(&self, block_index: u64, block_base: u64) -> Result<(), CacheError> {
        let (reply, receiver) = sync_channel(1);
        self.jobs.push_exec(WorkerJob::LoadRemoteToResident {
            block_index,
            block_base,
            reply,
        });
        Self::recv_unit_reply(receiver)
    }

    fn enqueue_remote_read(
        &self,
        block_index: u64,
        block_base: u64,
    ) -> Result<Vec<u8>, CacheError> {
        let (reply, receiver) = sync_channel(1);
        self.jobs.push_exec(WorkerJob::LoadRemoteForForegroundRead {
            block_index,
            block_base,
            reply,
        });
        Self::recv_block_reply(receiver)
    }

    fn enqueue_temp_read(&self, block_index: u64, valid_len: usize) -> Result<Vec<u8>, CacheError> {
        let (reply, receiver) = sync_channel(1);
        self.jobs.push_exec(WorkerJob::ReadTempForForeground {
            block_index,
            valid_len,
            reply,
        });
        Self::recv_block_reply(receiver)
    }

    fn enqueue_temp_install(&self, block_index: u64) -> Result<(), CacheError> {
        let (reply, receiver) = sync_channel(1);
        self.jobs
            .push_exec(WorkerJob::LoadTempToResident { block_index, reply });
        Self::recv_unit_reply(receiver)
    }

    fn enqueue_pre_write_materialize_read(
        &self,
        block_base: u64,
        reservation: crate::pre_write::PreWriteReservation,
        snapshot: crate::pre_write::PreWriteSnapshot,
    ) -> Result<Vec<u8>, CacheError> {
        let (reply, receiver) = sync_channel(1);
        self.jobs
            .push_exec(WorkerJob::MaterializePreWriteForForegroundRead {
                reservation,
                snapshot,
                block_base,
                reply,
            });
        Self::recv_block_reply(receiver)
    }

    fn enqueue_pre_write_drain(
        &self,
        reservation: crate::pre_write::PreWriteReservation,
        snapshot: crate::pre_write::PreWriteSnapshot,
        allow_deferred_failure: bool,
    ) -> Result<(), CacheError> {
        let (reply, receiver) = sync_channel(1);
        self.jobs.push_exec(WorkerJob::DrainPreWriteToTemp {
            drain: super::super::state::QueuedPreWriteDrain {
                reservation,
                snapshot,
            },
            allow_deferred_failure,
            reply: Some(reply),
        });
        Self::recv_unit_reply(receiver)
    }

    fn recv_unit_reply(receiver: Receiver<Result<(), CacheError>>) -> Result<(), CacheError> {
        receiver
            .recv()
            .map_err(|_| CacheError::InvariantViolation("worker unit reply channel closed"))?
    }

    fn recv_block_reply(
        receiver: Receiver<Result<Vec<u8>, CacheError>>,
    ) -> Result<Vec<u8>, CacheError> {
        receiver
            .recv()
            .map_err(|_| CacheError::InvariantViolation("worker block reply channel closed"))?
    }
}
