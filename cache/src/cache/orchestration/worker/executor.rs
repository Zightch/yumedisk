use std::sync::{Arc, Condvar, Mutex};

use super::super::transitions;
use super::super::{JobRuntime, WorkerJob};
use crate::AtIo;
use crate::CacheError;
use crate::cache::Cache;
use crate::cache::heavy_io_gate::HeavyIoGate;
use crate::cache::state::CacheRuntimeState;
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
        // 远端读发起前记录本地变更纪元：预取的附带块没有占位块保护，
        // 读返回时若纪元变了，说明这些块在读取期间被写过/写回过，字节可能已过期。
        let read_epoch = state.lock().unwrap().mutation_epoch();
        let window = Self::read_remote_window(
            layout,
            heavy_io_gate,
            right,
            block_base,
            read_len,
            #[cfg(any(test, feature = "test-hooks"))]
            hooks,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
        );
        let (loaded_block, readahead_blocks) = match window {
            Ok(window) => window,
            Err(error) => {
                // 失败必须撤销占位块，否则这块会永远停在 LoadingRemote。
                let mut state_guard = state.lock().unwrap();
                let _ =
                    transitions::finish_remote_load_failure(&mut state_guard, block_index);
                drop(state_guard);
                Self::notify_runtime_condvars(
                    state_changed,
                    block_local_changed,
                    resident_admission_changed,
                );
                return Err(error);
            }
        };
        let reply_block = loaded_block.clone();

        let mut state_guard = state.lock().unwrap();
        // 纪元变了说明远端读在读取期间遇到过本地写提交/写回。主块照常安装，
        // 但预取附带块没有占位块保护，旧字节不能装成 Ready 留给后续读命中。
        let remote_still_fresh = state_guard.mutation_epoch() == read_epoch;
        let result =
            transitions::finish_remote_load_success(&mut state_guard, block_index, loaded_block);
        if result.is_ok() && remote_still_fresh {
            for (extra_base, data) in readahead_blocks {
                let extra_index = extra_base / block_size as u64;
                if extra_index == block_index
                    || state_guard.flush.block_has_data(extra_base, block_size)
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

    /// 用 flush 数据 + 一次远端缺口读拼出请求块的权威视图。
    ///
    /// flush 命中部分在 state 锁内拷贝到块缓冲，因此 ack 之后仍然有效；
    /// 未被覆盖的字节才读远端。缺口合并成一次远端读：块内可能有多段缺口
    /// （例如 flush 只覆盖中间一段），逐段读会放大往返次数，而整段读最多
    /// 多读一个块的字节。
    ///
    /// 这里返回的是块视图，不安装 resident、不记录 hit、不做 admission；
    /// 是否进入 resident 由 resident/读策略决定。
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

        if let (Some(first), Some(last)) = (gaps.first(), gaps.last()) {
            // 一次远端读覆盖首尾缺口，读进临时缓冲后再按缺口回填，
            // 避免把中间 flush 已覆盖的字节冲掉。
            let span_len = usize::try_from(last.end - first.start)
                .map_err(|_| CacheError::ArithmeticOverflow("flush gap span"))?;
            let mut scratch = vec![0u8; span_len];
            Self::execute_right_read(
                heavy_io_gate.as_ref(),
                right,
                first.start,
                &mut scratch,
                #[cfg(any(test, feature = "test-hooks"))]
                hooks,
                #[cfg(any(test, feature = "test-hooks"))]
                heavy_io,
                #[cfg(any(test, feature = "test-hooks"))]
                HeavyIoStage::Worker,
            )?;
            for gap in &gaps {
                let source = usize::try_from(gap.start - first.start)
                    .map_err(|_| CacheError::ArithmeticOverflow("flush gap source"))?;
                let target = usize::try_from(gap.start - block_base)
                    .map_err(|_| CacheError::ArithmeticOverflow("flush gap target"))?;
                let length = usize::try_from(gap.end - gap.start)
                    .map_err(|_| CacheError::ArithmeticOverflow("flush gap length"))?;
                block[target..target + length]
                    .copy_from_slice(&scratch[source..source + length]);
            }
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
}
