mod span;

use super::Runtime;
use super::jobs::ReadJob;
use super::wait::WaitReason;
use crate::resident::Admission;
use crate::resident::LoadState;
use crate::touched::TouchedBlock;
use crate::{ByteIo, CacheError};
use std::sync::mpsc::sync_channel;

impl<R: ByteIo + 'static> Runtime<R> {
    pub(super) fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), CacheError> {
        if buffer.is_empty() {
            return Ok(());
        }
        let touched_blocks = self.layout.touched_blocks(offset, buffer.len())?;
        if self.should_bypass_read(offset, buffer.len(), &touched_blocks)? {
            self.execute_right_read(
                offset,
                buffer,
                #[cfg(any(test, feature = "test-hooks"))]
                crate::test_support::HeavyIoStage::Foreground,
            )?;
            return Ok(());
        }

        let block_size = self.layout.block_size_usize();

        // 多块读整段下发；不适用时退回逐块路径。
        if self.read_span_touched_blocks(&touched_blocks, buffer, block_size)? {
            return Ok(());
        }

        for touched in touched_blocks.iter() {
            self.read_touched_block(touched, buffer)?;
        }

        Ok(())
    }

    fn should_bypass_read(
        &self,
        offset: u64,
        length: usize,
        blocks: &[TouchedBlock],
    ) -> Result<bool, CacheError> {
        let threshold = self.config.large_read_bypass_bytes;
        if threshold == 0 || length < threshold as usize {
            return Ok(false);
        }

        let state = self.state.lock().unwrap();
        state.ensure_running()?;
        if state.flush.has_overlap(offset, offset + length as u64) {
            return Ok(false);
        }
        for touched in blocks {
            let block_index = touched.block_index;
            if state.resident.blocks_bypass(block_index) {
                return Ok(false);
            }
        }
        Ok(true)
    }

    fn read_touched_block(
        &self,
        touched: &TouchedBlock,
        buffer: &mut [u8],
    ) -> Result<(), CacheError> {
        let index = touched.block_index;
        let base = touched.block_base;
        let block_size = self.layout.block_size_usize();
        let mut state = self.state.lock().unwrap();
        loop {
            state.ensure_running()?;
            match state.resident.load_state(index) {
                Some(LoadState::Ready) => {
                    state.resident.copy_ready(touched, buffer)?;
                    state.resident.record_hit(index)?;
                    return Ok(());
                }
                Some(LoadState::LoadingRemote) => {
                    state = self.wait_for_state(state, WaitReason::RemoteLoad);
                    continue;
                }
                None => {}
            }

            let remote_len = if state.flush.block_has_data(base, block_size) {
                None
            } else {
                match state.resident.reserve_load(index)? {
                    Admission::Reserved => Some(state.readahead.window(
                        base,
                        block_size,
                        self.config.readahead_bytes as usize,
                    )),
                    Admission::Loading => {
                        state = self.wait_for_state(state, WaitReason::ResidentAdmission);
                        continue;
                    }
                    Admission::Dirty(victim) => {
                        let result = state.submit_dirty(
                            victim,
                            self.layout.block_base(victim)?,
                            &self.config,
                        )?;
                        state = self.finish_submission(state, result);
                        continue;
                    }
                }
            };
            drop(state);
            let (reply, receiver) = sync_channel(1);
            let job = match remote_len {
                Some(read_len) => ReadJob::Remote {
                    block_index: index,
                    block_base: base,
                    read_len,
                    reply,
                },
                None => ReadJob::Flush {
                    block_index: index,
                    reply,
                },
            };
            self.jobs.exec.push(job);
            let block = receiver.recv().map_err(|_| {
                crate::CacheFault::InvariantViolation("worker block reply channel closed")
            })??;
            touched.copy_from_block(&block, buffer)?;
            return Ok(());
        }
    }
}
