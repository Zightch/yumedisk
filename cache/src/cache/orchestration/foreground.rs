use std::sync::MutexGuard;
use std::sync::mpsc::{Receiver, sync_channel};
#[cfg(any(test, feature = "test-hooks"))]
use std::time::Instant;

use super::super::Cache;
use super::super::state::{CacheRuntimeState, ReadBlockAction, WaitReason, WriteBlockAction};
use super::WorkerJob;
use crate::flush::FlushPolicy;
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
                ReadBlockAction::FlushDirtyVictim { block_index } => {
                    let block_base = self.layout.block_base(block_index)?;
                    let ranges = Self::resident_dirty_ranges(&state, block_index, block_base)?;
                    state = self.submit_flush_ranges(
                        state,
                        &ranges,
                        FlushPolicy::Hold {
                            ttl: self.config.flush_merge_ttl,
                        },
                    )?;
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
    ) -> Result<(), CacheError> {
        let mut state = self.state.lock().unwrap();
        loop {
            state.ensure_running()?;
            let action = self.plan_write_touched_block(&mut state, touched, data)?;
            match action {
                WriteBlockAction::Patched => return Ok(()),
                WriteBlockAction::SubmitFlush {
                    block_base,
                    range,
                    policy,
                } => {
                    let slice = Self::patch_slice(touched, data)?;
                    let ranges = [(block_base + range.start as u64, slice.to_vec())];
                    let _state = self.submit_flush_ranges(state, &ranges, policy)?;
                    return Ok(());
                }
                WriteBlockAction::Wait(reason) => {
                    state = self.wait_for_state(state, reason)?;
                }
            }
        }
    }

    /// 把一组 dirty range 提交给 flush 层。
    ///
    /// 与 `inflight` 重叠时阻塞当前提交者；pending 字节超过上限时先让调度器
    /// 派发最老范围，再阻塞等待容量释放。
    pub(in crate::cache) fn submit_flush_ranges<'a>(
        &self,
        state: MutexGuard<'a, CacheRuntimeState>,
        ranges: &[(u64, Vec<u8>)],
        policy: FlushPolicy,
    ) -> Result<MutexGuard<'a, CacheRuntimeState>, CacheError> {
        Self::submit_flush_ranges_with(
            &self.state_changed,
            &self.producer_changed,
            self.config.flush_pending_limit_bytes,
            state,
            ranges,
            policy,
        )
    }

    pub(in crate::cache) fn submit_flush_ranges_with<'a>(
        state_changed: &std::sync::Condvar,
        producer_changed: &std::sync::Condvar,
        pending_limit_bytes: usize,
        mut state: MutexGuard<'a, CacheRuntimeState>,
        ranges: &[(u64, Vec<u8>)],
        policy: FlushPolicy,
    ) -> Result<MutexGuard<'a, CacheRuntimeState>, CacheError> {
        if ranges.is_empty() {
            return Ok(state);
        }

        let new_bytes: usize = ranges.iter().map(|(_, data)| data.len()).sum();
        loop {
            state.ensure_running()?;
            let overlaps_inflight = ranges.iter().any(|(start, data)| {
                let end = *start + data.len() as u64;
                state.flush.overlaps_inflight(*start, end)
            });
            if overlaps_inflight {
                state = state_changed.wait(state).unwrap();
                continue;
            }
            let pending_bytes = state.flush.pending_bytes();
            // 单个超过上限的提交在 pending 为空时直接放行，否则会永久阻塞。
            if pending_bytes > 0
                && pending_bytes.saturating_add(new_bytes) > pending_limit_bytes
            {
                producer_changed.notify_one();
                state = state_changed.wait(state).unwrap();
                continue;
            }
            break;
        }

        let now = std::time::Instant::now();
        for (start, data) in ranges {
            state.flush.submit(*start, data, policy, now);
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

    fn recv_block_reply(
        receiver: Receiver<Result<Vec<u8>, CacheError>>,
    ) -> Result<Vec<u8>, CacheError> {
        receiver
            .recv()
            .map_err(|_| CacheError::InvariantViolation("worker block reply channel closed"))?
    }
}
