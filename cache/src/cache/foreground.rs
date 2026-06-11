use std::sync::MutexGuard;
#[cfg(any(test, feature = "test-hooks"))]
use std::time::Instant;

use super::Cache;
use super::state::{CacheState, ReadBlockAction, WaitReason, WriteBlockAction};
use crate::block::TouchedBlock;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::WaitKind;
use crate::{AtIo, CacheError};

impl<R: AtIo + 'static> Cache<R> {
    pub(super) fn read_touched_block(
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
                    let write_result = self.write_dirty_victim_snapshot(&reservation);

                    let mut state = self.state.lock().unwrap();
                    self.finish_dirty_victim_snapshot(
                        &mut state,
                        &reservation,
                        write_result.is_ok(),
                    )?;
                    let result = write_result;
                    drop(state);
                    self.state_changed.notify_all();
                    result?;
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
                    let mut loaded_block = vec![0u8; valid_len];
                    let read_result = self.read_right_block(block_base, &mut loaded_block);

                    let mut state = self.state.lock().unwrap();
                    match read_result {
                        Ok(()) => {
                            state
                                .resident
                                .finish_remote_load(block_index, loaded_block)?;
                            self.copy_ready_block(&state, touched, buffer)?;
                            drop(state);
                            self.state_changed.notify_all();
                            return Ok(());
                        }
                        Err(read_error) => match state.resident.abort_remote_load(block_index) {
                            Ok(()) => {
                                drop(state);
                                self.state_changed.notify_all();
                                return Err(read_error);
                            }
                            Err(rollback_error) => {
                                drop(state);
                                self.state_changed.notify_all();
                                return Err(rollback_error);
                            }
                        },
                    }
                }
            }
        }
    }

    pub(super) fn write_touched_block(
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
                    let write_result = self.write_dirty_victim_snapshot(&reservation);

                    let mut state = self.state.lock().unwrap();
                    self.finish_dirty_victim_snapshot(
                        &mut state,
                        &reservation,
                        write_result.is_ok(),
                    )?;
                    let result = write_result;
                    drop(state);
                    self.state_changed.notify_all();
                    result?;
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
                    let mut loaded_block = vec![0u8; valid_len];
                    let read_result = self.read_right_block(block_base, &mut loaded_block);

                    let mut state = self.state.lock().unwrap();
                    match read_result {
                        Ok(()) => {
                            state
                                .resident
                                .finish_remote_load(block_index, loaded_block)?;
                            drop(state);
                            self.state_changed.notify_all();
                            return Ok(());
                        }
                        Err(read_error) => match state.resident.abort_remote_load(block_index) {
                            Ok(()) => {
                                drop(state);
                                self.state_changed.notify_all();
                                return Err(read_error);
                            }
                            Err(rollback_error) => {
                                drop(state);
                                self.state_changed.notify_all();
                                return Err(rollback_error);
                            }
                        },
                    }
                }
            }
        }
    }

    fn wait_for_state_change(
        &self,
        mut state: MutexGuard<'_, CacheState>,
        waiting_for_temp_slot: &mut bool,
        reason: WaitReason,
    ) -> Result<(), CacheError> {
        match reason {
            WaitReason::Generic => {
                Self::release_foreground_dirty_waiter(&mut state, waiting_for_temp_slot)?;
            }
            WaitReason::DirtyEvictionTempSlot => {
                if !*waiting_for_temp_slot {
                    state.foreground_dirty_eviction_waiters += 1;
                    *waiting_for_temp_slot = true;
                }
            }
            WaitReason::SpilledDirtyFlush => {
                Self::release_foreground_dirty_waiter(&mut state, waiting_for_temp_slot)?;
                state.force_flush_requested = true;
                self.state_changed.notify_all();
            }
        }

        #[cfg(any(test, feature = "test-hooks"))]
        let wait_started_at = Instant::now();
        state = self.state_changed.wait(state).unwrap();
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps.waits().record(
            match reason {
                WaitReason::Generic => WaitKind::Generic,
                WaitReason::DirtyEvictionTempSlot => WaitKind::TempSlot,
                WaitReason::SpilledDirtyFlush => WaitKind::SpilledDirtyFlush,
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
        state: &mut CacheState,
        waiting_for_temp_slot: &mut bool,
    ) -> Result<(), CacheError> {
        if !*waiting_for_temp_slot {
            return Ok(());
        }
        if state.foreground_dirty_eviction_waiters == 0 {
            return Err(CacheError::InvariantViolation(
                "foreground dirty eviction waiter count underflow",
            ));
        }

        state.foreground_dirty_eviction_waiters -= 1;
        *waiting_for_temp_slot = false;
        Ok(())
    }
}
