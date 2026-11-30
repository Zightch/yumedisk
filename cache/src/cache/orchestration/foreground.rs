use std::sync::MutexGuard;
use std::sync::mpsc::{Receiver, sync_channel};
#[cfg(any(test, feature = "test-hooks"))]
use std::time::Instant;

use super::super::Cache;
use super::super::state::{CacheRuntimeState, ReadBlockAction, WaitReason, WriteBlockAction};
use super::WorkerJob;
use crate::flush::FlushState;
use crate::pre_write::PreWriteSnapshot;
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
        read_len: usize,
    ) -> Result<(), CacheError> {
        let mut state = self.state.lock().unwrap();
        loop {
            state.ensure_running()?;
            let action =
                self.plan_read_touched_block(&mut state, touched, buffer, valid_len, read_len)?;
            match action {
                ReadBlockAction::Copied => return Ok(()),
                ReadBlockAction::LoadRemote {
                    block_index,
                    block_base,
                    read_len,
                } => {
                    drop(state);
                    let loaded_block =
                        self.enqueue_remote_read(block_index, block_base, read_len)?;
                    touched.copy_from_block(&loaded_block, buffer)?;
                    return Ok(());
                }
                ReadBlockAction::LoadFlush { block_index } => {
                    drop(state);
                    let loaded_block = self.enqueue_flush_read(block_index)?;
                    touched.copy_from_block(&loaded_block, buffer)?;
                    return Ok(());
                }
                ReadBlockAction::MaterializePreWrite {
                    reservation,
                    snapshot,
                } => {
                    drop(state);
                    let loaded_block = self.enqueue_pre_write_materialize_read(
                        touched.block_base,
                        reservation,
                        snapshot,
                    )?;
                    touched.copy_from_block(&loaded_block, buffer)?;
                    return Ok(());
                }
                ReadBlockAction::FlushDirtyVictim { block_index } => {
                    let block_base = self.layout.block_base(block_index)?;
                    let ranges = Self::resident_dirty_ranges(&state, block_index, block_base)?;
                    state = self.submit_flush_ranges(state, &ranges)?;
                    state.resident.clear_dirty_ranges(block_index)?;
                }
                ReadBlockAction::Wait(reason) => {
                    state = self.wait_for_state(state, reason)?;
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
        let mut state = self.state.lock().unwrap();
        loop {
            state.ensure_running()?;
            let action = self.plan_write_touched_block(&mut state, touched, data, valid_len)?;
            match action {
                WriteBlockAction::Patched => return Ok(()),
                WriteBlockAction::PreWritePatched => {
                    drop(state);
                    self.producer_changed.notify_one();
                    return Ok(());
                }
                WriteBlockAction::SubmitPreWrite {
                    reservation,
                    snapshot,
                    retry_after,
                } => {
                    let block_base = self.layout.block_base(reservation.block_index)?;
                    let ranges = Self::snapshot_ranges(block_base, &snapshot);
                    state = self.submit_flush_ranges(state, &ranges)?;
                    super::transitions::finish_pre_write_flush_submit(&mut state, &reservation)?;
                    drop(state);
                    self.notify_runtime_waiters();
                    self.producer_changed.notify_one();
                    if !retry_after {
                        return Ok(());
                    }
                    state = self.state.lock().unwrap();
                }
                WriteBlockAction::FlushDirtyVictim { block_index } => {
                    let block_base = self.layout.block_base(block_index)?;
                    let ranges = Self::resident_dirty_ranges(&state, block_index, block_base)?;
                    state = self.submit_flush_ranges(state, &ranges)?;
                    state.resident.clear_dirty_ranges(block_index)?;
                }
                WriteBlockAction::LoadFlushForInstall { block_index } => {
                    drop(state);
                    self.enqueue_flush_install(block_index)?;
                    let mut state = self.state.lock().unwrap();
                    Self::record_resident_hit_locked(&mut state, block_index)?;
                    drop(state);
                    self.notify_runtime_waiters();
                    return Ok(());
                }
                WriteBlockAction::Wait(reason) => {
                    state = self.wait_for_state(state, reason)?;
                }
            }
        }
    }

    /// 把一组 dirty range 提交给 flush 层；与 inflight 重叠时阻塞等待。
    pub(in crate::cache) fn submit_flush_ranges<'a>(
        &self,
        state: MutexGuard<'a, CacheRuntimeState>,
        ranges: &[(u64, Vec<u8>)],
    ) -> Result<MutexGuard<'a, CacheRuntimeState>, CacheError> {
        Self::submit_flush_ranges_with(&self.state_changed, &self.producer_changed, state, ranges)
    }

    pub(in crate::cache) fn submit_flush_ranges_with<'a>(
        state_changed: &std::sync::Condvar,
        producer_changed: &std::sync::Condvar,
        mut state: MutexGuard<'a, CacheRuntimeState>,
        ranges: &[(u64, Vec<u8>)],
    ) -> Result<MutexGuard<'a, CacheRuntimeState>, CacheError> {
        if ranges.is_empty() {
            return Ok(state);
        }

        let overlaps_inflight = |flush: &FlushState| {
            ranges.iter().any(|(start, data)| {
                let end = *start + data.len() as u64;
                flush.overlaps_inflight(*start, end)
            })
        };
        while overlaps_inflight(&state.flush) {
            state.ensure_running()?;
            state = state_changed.wait(state).unwrap();
        }

        for (start, data) in ranges {
            state.flush.submit(*start, data);
        }
        producer_changed.notify_one();
        Ok(state)
    }

    pub(in crate::cache) fn resident_dirty_ranges(
        state: &CacheRuntimeState,
        block_index: u64,
        block_base: u64,
    ) -> Result<Vec<(u64, Vec<u8>)>, CacheError> {
        let entry = state
            .resident
            .get(block_index)
            .ok_or(CacheError::InvariantViolation(
                "resident dirty victim missing during flush submit",
            ))?;
        if entry.state.dirty_ranges.is_empty() {
            return Ok(Vec::new());
        }

        let mut ranges = entry.state.dirty_ranges.clone();
        ranges.sort_by_key(|range| range.start);
        let mut merged: Vec<std::ops::Range<usize>> = Vec::with_capacity(ranges.len());
        for range in ranges {
            if let Some(last) = merged.last_mut()
                && range.start <= last.end
            {
                last.end = last.end.max(range.end);
                continue;
            }
            merged.push(range);
        }

        Ok(merged
            .into_iter()
            .map(|range| (block_base + range.start as u64, entry.data[range].to_vec()))
            .collect())
    }

    pub(in crate::cache) fn snapshot_ranges(
        block_base: u64,
        snapshot: &PreWriteSnapshot,
    ) -> Vec<(u64, Vec<u8>)> {
        snapshot
            .covered_ranges
            .iter()
            .map(|range| {
                (
                    block_base + range.start as u64,
                    snapshot.data[range.clone()].to_vec(),
                )
            })
            .collect()
    }

    fn wait_for_state<'a>(
        &self,
        state: MutexGuard<'a, CacheRuntimeState>,
        reason: WaitReason,
    ) -> Result<MutexGuard<'a, CacheRuntimeState>, CacheError> {
        #[cfg(any(test, feature = "test-hooks"))]
        let wait_started_at = Instant::now();
        let state = match reason {
            WaitReason::BlockLocal(_) => self.block_local_changed.wait(state).unwrap(),
            WaitReason::ResidentAdmission(_) => {
                self.resident_admission_changed.wait(state).unwrap()
            }
        };
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps.waits().record(
            match reason {
                WaitReason::BlockLocal(_) => WaitKind::BlockLocal,
                WaitReason::ResidentAdmission(_) => WaitKind::ResidentAdmission,
            },
            wait_started_at.elapsed(),
        );
        state.ensure_running()?;
        Ok(state)
    }

    fn enqueue_remote_read(
        &self,
        block_index: u64,
        block_base: u64,
        read_len: usize,
    ) -> Result<Vec<u8>, CacheError> {
        let (reply, receiver) = sync_channel(1);
        self.jobs.push_exec(WorkerJob::LoadRemoteForForegroundRead {
            block_index,
            block_base,
            read_len,
            reply,
        });
        Self::recv_block_reply(receiver)
    }

    fn enqueue_flush_read(&self, block_index: u64) -> Result<Vec<u8>, CacheError> {
        let (reply, receiver) = sync_channel(1);
        self.jobs
            .push_exec(WorkerJob::LoadFlushForForegroundRead { block_index, reply });
        Self::recv_block_reply(receiver)
    }

    fn enqueue_flush_install(&self, block_index: u64) -> Result<(), CacheError> {
        let (reply, receiver) = sync_channel(1);
        self.jobs
            .push_exec(WorkerJob::LoadFlushToResident { block_index, reply });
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
