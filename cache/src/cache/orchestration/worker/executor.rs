use std::ops::Range;
use std::sync::{Arc, Condvar, Mutex};

use super::super::transitions;
use super::super::{JobRuntime, WorkerJob};
use crate::AtIo;
use crate::CacheError;
use crate::cache::Cache;
use crate::cache::heavy_io_gate::HeavyIoGate;
use crate::cache::state::CacheRuntimeState;
use crate::pre_write::{PreWriteReservation, PreWriteSnapshot};
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{HeavyIoRecorder, HeavyIoStage, TestHooks};
use crate::touched::TouchedLayout;

impl<R: AtIo + 'static> Cache<R> {
    pub(super) fn run_executor_worker(
        layout: TouchedLayout,
        state: Arc<Mutex<CacheRuntimeState>>,
        state_changed: Arc<Condvar>,
        block_local_changed: Arc<Condvar>,
        resident_admission_changed: Arc<Condvar>,
        jobs: Arc<JobRuntime>,
        heavy_io_gate: Arc<HeavyIoGate>,
        right: Arc<R>,
        #[cfg(any(test, feature = "test-hooks"))] hooks: TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: HeavyIoRecorder,
    ) {
        loop {
            let Some(job) = jobs.pop_exec_wait() else {
                return;
            };
            match job {
                WorkerJob::LoadRemoteForForegroundRead {
                    block_index,
                    block_base,
                    read_len,
                    reply,
                } => {
                    let result = Self::load_remote_for_read(
                        &layout,
                        &state,
                        &state_changed,
                        &block_local_changed,
                        &resident_admission_changed,
                        &heavy_io_gate,
                        right.as_ref(),
                        block_index,
                        block_base,
                        read_len,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &hooks,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &heavy_io,
                    );
                    let _ = reply.send(result);
                }
                WorkerJob::LoadFlushForForegroundRead { block_index, reply } => {
                    let result = Self::load_flush_for_read(
                        &layout,
                        &state,
                        &heavy_io_gate,
                        right.as_ref(),
                        block_index,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &hooks,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &heavy_io,
                    );
                    let _ = reply.send(result);
                }
                WorkerJob::LoadFlushToResident { block_index, reply } => {
                    let result = Self::load_flush_to_resident(
                        &layout,
                        &state,
                        &state_changed,
                        &block_local_changed,
                        &resident_admission_changed,
                        &heavy_io_gate,
                        right.as_ref(),
                        block_index,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &hooks,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &heavy_io,
                    );
                    let _ = reply.send(result);
                }
                WorkerJob::MaterializePreWriteForForegroundRead {
                    reservation,
                    snapshot,
                    block_base,
                    reply,
                } => {
                    let result = Self::materialize_pre_write_to_resident_for_read(
                        &layout,
                        &state,
                        &state_changed,
                        &block_local_changed,
                        &resident_admission_changed,
                        &heavy_io_gate,
                        right.as_ref(),
                        reservation,
                        snapshot,
                        block_base,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &hooks,
                        #[cfg(any(test, feature = "test-hooks"))]
                        &heavy_io,
                    );
                    let _ = reply.send(result);
                }
                WorkerJob::FlushRange { .. } => {
                    panic!("executor worker must not receive flush job");
                }
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn load_remote_for_read(
        layout: &TouchedLayout,
        state: &Arc<Mutex<CacheRuntimeState>>,
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
        heavy_io_gate: &Arc<HeavyIoGate>,
        right: &R,
        block_index: u64,
        block_base: u64,
        read_len: usize,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<Vec<u8>, CacheError> {
        let block_size = layout.block_size_usize()?;
        let (loaded_block, readahead_blocks) = Self::read_remote_window(
            layout,
            heavy_io_gate,
            right,
            block_base,
            read_len,
            #[cfg(any(test, feature = "test-hooks"))]
            hooks,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
        )?;
        let reply_block = loaded_block.clone();

        let mut state_guard = state.lock().unwrap();
        let result =
            transitions::finish_remote_load_success(&mut state_guard, block_index, loaded_block);
        if result.is_ok() {
            for (extra_base, data) in readahead_blocks {
                let extra_index = extra_base / block_size as u64;
                if extra_index == block_index
                    || state_guard.flush.block_has_data(extra_base, block_size)
                    || state_guard.pre_write.lookup(extra_index).is_some()
                {
                    continue;
                }
                let _ = state_guard
                    .resident
                    .try_insert_ready(extra_index, data, block_size)?;
            }
        }
        drop(state_guard);
        Self::notify_runtime_condvars(
            state_changed,
            block_local_changed,
            resident_admission_changed,
        );
        result?;
        Ok(reply_block)
    }

    #[allow(clippy::too_many_arguments)]
    fn load_flush_for_read(
        layout: &TouchedLayout,
        state: &Arc<Mutex<CacheRuntimeState>>,
        heavy_io_gate: &Arc<HeavyIoGate>,
        right: &R,
        block_index: u64,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<Vec<u8>, CacheError> {
        let block_base = layout.block_base(block_index)?;
        Self::read_flush_block(
            layout,
            state,
            heavy_io_gate,
            right,
            block_base,
            #[cfg(any(test, feature = "test-hooks"))]
            hooks,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
        )
    }

    #[allow(clippy::too_many_arguments)]
    fn load_flush_to_resident(
        layout: &TouchedLayout,
        state: &Arc<Mutex<CacheRuntimeState>>,
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
        heavy_io_gate: &Arc<HeavyIoGate>,
        right: &R,
        block_index: u64,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<(), CacheError> {
        let block_base = layout.block_base(block_index)?;
        let block = Self::read_flush_block(
            layout,
            state,
            heavy_io_gate,
            right,
            block_base,
            #[cfg(any(test, feature = "test-hooks"))]
            hooks,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
        )?;

        let mut block = block;
        let mut state_guard = state.lock().unwrap();
        // 在同一个锁内重新 overlay，保证安装前把最新提交的 pending 数据合并进来。
        state_guard.flush.overlay_block(block_base, &mut block)?;
        let result = transitions::finish_remote_load_success(&mut state_guard, block_index, block);
        drop(state_guard);
        Self::notify_runtime_condvars(
            state_changed,
            block_local_changed,
            resident_admission_changed,
        );
        result
    }

    /// 用 flush 数据 + 远端缺口拼出一个完整块。返回的块已经包含调用时刻的 pending 数据。
    fn read_flush_block(
        layout: &TouchedLayout,
        state: &Arc<Mutex<CacheRuntimeState>>,
        heavy_io_gate: &Arc<HeavyIoGate>,
        right: &R,
        block_base: u64,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<Vec<u8>, CacheError> {
        let block_size = layout.block_size_usize()?;
        let mut block = vec![0u8; block_size];
        let gaps = {
            let state_guard = state.lock().unwrap();
            state_guard.ensure_running()?;
            state_guard.flush.overlay_block(block_base, &mut block)?
        };

        for gap in gaps {
            let start = usize::try_from(gap.start - block_base)
                .map_err(|_| CacheError::ArithmeticOverflow("flush gap start"))?;
            let length = usize::try_from(gap.end - gap.start)
                .map_err(|_| CacheError::ArithmeticOverflow("flush gap length"))?;
            Self::execute_right_read(
                heavy_io_gate.as_ref(),
                right,
                gap.start,
                &mut block[start..start + length],
                #[cfg(any(test, feature = "test-hooks"))]
                hooks,
                #[cfg(any(test, feature = "test-hooks"))]
                heavy_io,
                #[cfg(any(test, feature = "test-hooks"))]
                HeavyIoStage::Worker,
            )?;
        }

        Ok(block)
    }

    fn read_remote_window(
        layout: &TouchedLayout,
        heavy_io_gate: &Arc<HeavyIoGate>,
        right: &R,
        block_base: u64,
        read_len: usize,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<(Vec<u8>, Vec<(u64, Vec<u8>)>), CacheError> {
        let block_size = layout.block_size_usize()?;
        let read_len = read_len.max(block_size);
        let mut buffer = vec![0u8; read_len];
        let mut result = Self::execute_right_read(
            heavy_io_gate.as_ref(),
            right,
            block_base,
            &mut buffer,
            #[cfg(any(test, feature = "test-hooks"))]
            hooks,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
            #[cfg(any(test, feature = "test-hooks"))]
            HeavyIoStage::Worker,
        );
        if result.is_err() && read_len > block_size {
            buffer.truncate(block_size);
            result = Self::execute_right_read(
                heavy_io_gate.as_ref(),
                right,
                block_base,
                &mut buffer,
                #[cfg(any(test, feature = "test-hooks"))]
                hooks,
                #[cfg(any(test, feature = "test-hooks"))]
                heavy_io,
                #[cfg(any(test, feature = "test-hooks"))]
                HeavyIoStage::Worker,
            );
        }
        result?;

        let loaded_block = buffer[..block_size].to_vec();
        let mut extra_blocks = Vec::new();
        let mut offset = block_size;
        while offset + block_size <= buffer.len() {
            extra_blocks.push((
                block_base + offset as u64,
                buffer[offset..offset + block_size].to_vec(),
            ));
            offset += block_size;
        }
        Ok((loaded_block, extra_blocks))
    }

    /// 把 `pre_write` 快照还原成一个完整的块。
    ///
    /// 快照已覆盖整块时直接取快照数据；否则先读右块，再把覆盖区间 overlay 上去。
    fn materialize_pre_write_block(
        layout: &TouchedLayout,
        heavy_io_gate: &Arc<HeavyIoGate>,
        right: &R,
        block_base: u64,
        data: &[u8],
        covered_ranges: &[Range<usize>],
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<Vec<u8>, CacheError> {
        if covered_ranges.len() == 1
            && covered_ranges[0].start == 0
            && covered_ranges[0].end == data.len()
        {
            return Ok(data.to_vec());
        }

        let mut block = vec![0u8; layout.block_size_usize()?];
        Self::execute_right_read(
            heavy_io_gate.as_ref(),
            right,
            block_base,
            &mut block,
            #[cfg(any(test, feature = "test-hooks"))]
            hooks,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
            #[cfg(any(test, feature = "test-hooks"))]
            HeavyIoStage::Worker,
        )?;
        crate::pre_write::ranges::overlay_ranges(data, covered_ranges, &mut block)?;
        Ok(block)
    }

    #[allow(clippy::too_many_arguments)]
    fn materialize_pre_write_to_resident_for_read(
        layout: &TouchedLayout,
        state: &Arc<Mutex<CacheRuntimeState>>,
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
        heavy_io_gate: &Arc<HeavyIoGate>,
        right: &R,
        reservation: PreWriteReservation,
        snapshot: PreWriteSnapshot,
        block_base: u64,
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
    ) -> Result<Vec<u8>, CacheError> {
        let materialized_result = Self::materialize_pre_write_block(
            layout,
            heavy_io_gate,
            right,
            block_base,
            &snapshot.data,
            &snapshot.covered_ranges,
            #[cfg(any(test, feature = "test-hooks"))]
            hooks,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
        );
        let materialized_block = match materialized_result {
            Ok(block) => block,
            Err(error) => {
                let mut state_guard = state.lock().unwrap();
                let rollback_result = transitions::finish_pre_write_materialize_failure(
                    &mut state_guard,
                    &reservation,
                );
                drop(state_guard);
                Self::notify_runtime_condvars(
                    state_changed,
                    block_local_changed,
                    resident_admission_changed,
                );
                rollback_result?;
                return Err(error);
            }
        };
        let reply_block = materialized_block.clone();

        let mut state_guard = state.lock().unwrap();
        let result = transitions::finish_pre_write_materialize_success(
            &mut state_guard,
            &reservation,
            materialized_block,
            &snapshot.covered_ranges,
        );
        let final_result = if let Err(error) = result {
            let _ =
                transitions::finish_pre_write_materialize_failure(&mut state_guard, &reservation);
            Err(error)
        } else {
            Ok(())
        };
        drop(state_guard);
        Self::notify_runtime_condvars(
            state_changed,
            block_local_changed,
            resident_admission_changed,
        );
        final_result?;
        Ok(reply_block)
    }
}
