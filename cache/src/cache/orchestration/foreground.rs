use std::sync::MutexGuard;
use std::sync::mpsc::{Receiver, sync_channel};
#[cfg(any(test, feature = "test-hooks"))]
use std::time::Instant;

use super::super::Cache;
use super::super::state::{CacheRuntimeState, ReadBlockAction, WaitReason, WriteBlockAction};
use super::WorkerJob;
use crate::flush::FlushPolicy;
use crate::resident::LoadState;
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
        let mut state = self.state.lock().unwrap();
        loop {
            state.ensure_running()?;
            let action = self.plan_read_touched_block(&mut state, touched, buffer, valid_len)?;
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
                    state = self.flush_dirty_victim(state, block_index, block_base)?;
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
                    let slice = Self::patch_slice(touched, data)?.to_vec();
                    let ranges = [(block_base + range.start as u64, slice)];
                    let mut state_after_wait = Self::wait_for_flush_submission(
                        &self.state_changed,
                        &self.producer_changed,
                        self.config.flush_pending_limit_bytes,
                        state,
                        &ranges,
                    )?;
                    if state_after_wait.resident.get(touched.block_index).is_some() {
                        // 等待期间读线程把同一块装进了 resident。重新走 plan：
                        // Ready 直接 patch，LoadingRemote 继续等待加载完成，
                        // 绝不能在加载/安装并发时把写前的旧字节留下。
                        state = state_after_wait;
                        continue;
                    }
                    Self::submit_flush_ranges_locked(&mut state_after_wait, &ranges, policy);
                    self.producer_changed.notify_one();
                    return Ok(());
                }
                WriteBlockAction::Wait(reason) => {
                    state = self.wait_for_state(state, reason)?;
                }
            }
        }
    }

    /// 把一组范围提交给 flush 层（调用方已确认可以提交，并持有 state 锁）。
    pub(in crate::cache) fn submit_flush_ranges_locked(
        state: &mut CacheRuntimeState,
        ranges: &[(u64, Vec<u8>)],
        policy: FlushPolicy,
    ) {
        let now = std::time::Instant::now();
        for (start, data) in ranges {
            state.flush.submit(*start, data, policy, now);
        }
        if !ranges.is_empty() {
            state.note_remote_mutation();
        }
    }

    /// 等 flush 能接收这批范围；返回时仍持有 state 锁。
    ///
    /// `ranges` 只用于判定等待条件。等待会让出锁，期间同一块可能被再次写入
    /// 或装入 resident，所以调用方在返回后必须按锁内最新状态重新裁决
    /// （见 `flush_dirty_victim` 与写路径的 resident 复查）。
    pub(in crate::cache) fn wait_for_flush_submission<'a>(
        state_changed: &std::sync::Condvar,
        producer_changed: &std::sync::Condvar,
        pending_limit_bytes: usize,
        mut state: MutexGuard<'a, CacheRuntimeState>,
        ranges: &[(u64, Vec<u8>)],
    ) -> Result<MutexGuard<'a, CacheRuntimeState>, CacheError> {
        let mut capacity_waiter = false;
        loop {
            if let Err(error) = state.ensure_running() {
                if capacity_waiter {
                    state.flush.end_capacity_wait();
                }
                return Err(error);
            }

            if Self::flush_submission_allowed(&state, ranges, pending_limit_bytes) {
                if capacity_waiter {
                    state.flush.end_capacity_wait();
                }
                return Ok(state);
            }

            let capacity_blocked =
                Self::flush_capacity_blocked(&state, ranges, pending_limit_bytes);
            if capacity_blocked && !capacity_waiter {
                state.flush.begin_capacity_wait();
                capacity_waiter = true;
            } else if !capacity_blocked && capacity_waiter {
                state.flush.end_capacity_wait();
                capacity_waiter = false;
            }
            // 唤醒调度器重新评估 TTL/容量，尤其是 pending 正好等于上限、
            // 按 TTL 选不出范围的时候，需要它至少派发一个最老范围。
            producer_changed.notify_one();
            state = state_changed.wait(state).unwrap();
        }
    }

    fn flush_submission_allowed(
        state: &CacheRuntimeState,
        ranges: &[(u64, Vec<u8>)],
        pending_limit_bytes: usize,
    ) -> bool {
        let overlaps_inflight = ranges.iter().any(|(start, data)| {
            let end = *start + data.len() as u64;
            state.flush.overlaps_inflight(*start, end)
        });
        !overlaps_inflight && !Self::flush_capacity_blocked(state, ranges, pending_limit_bytes)
    }

    fn flush_capacity_blocked(
        state: &CacheRuntimeState,
        ranges: &[(u64, Vec<u8>)],
        pending_limit_bytes: usize,
    ) -> bool {
        let new_bytes: usize = ranges.iter().map(|(_, data)| data.len()).sum();
        let pending_bytes = state.flush.pending_bytes();
        // 单个超过上限的提交在 pending 为空时直接放行，否则会永久阻塞。
        pending_bytes > 0 && pending_bytes.saturating_add(new_bytes) > pending_limit_bytes
    }

    /// 淘汰脏块前把它当前的脏范围提交给 flush，然后清掉这些标记。
    ///
    /// 提交可能因为 inflight 重叠或容量上限让出状态锁；等待期间同一块可能被再次
    /// 写入（patch 成新的脏范围）。因此唤醒后必须在同一把锁内重新取脏范围再提交、
    /// 再清除：只清除确实提交过的最新快照，绝不丢等待期间到达的新写。
    fn flush_dirty_victim<'a>(
        &self,
        mut state: MutexGuard<'a, CacheRuntimeState>,
        block_index: u64,
        block_base: u64,
    ) -> Result<MutexGuard<'a, CacheRuntimeState>, CacheError> {
        let policy = FlushPolicy::Hold {
            ttl: self.config.flush_merge_ttl,
        };
        loop {
            let still_dirty = state.resident.get(block_index).is_some_and(|entry| {
                entry.state.load_state == LoadState::Ready && !entry.state.dirty_ranges.is_empty()
            });
            if !still_dirty {
                // 等待期间块已被其他路径处理（清脏/淘汰），交给调用方重新裁决。
                return Ok(state);
            }

            let ranges = Self::resident_dirty_ranges(&state, block_index, block_base)?;
            if ranges.is_empty() {
                return Ok(state);
            }

            if Self::flush_submission_allowed(
                &state,
                &ranges,
                self.config.flush_pending_limit_bytes,
            ) {
                Self::submit_flush_ranges_locked(&mut state, &ranges, policy);
                state.resident.clear_dirty_ranges(block_index)?;
                self.producer_changed.notify_one();
                return Ok(state);
            }

            state = Self::wait_for_flush_submission(
                &self.state_changed,
                &self.producer_changed,
                self.config.flush_pending_limit_bytes,
                state,
                &ranges,
            )?;
        }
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
