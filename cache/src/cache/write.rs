use super::{Runtime, state::CacheRuntimeState};
use crate::flush::{FlushPolicy, Submission};
use crate::resident::LoadState;
use crate::{ByteIo, CacheError};

use super::wait::WaitReason;

impl<R: ByteIo> Runtime<R> {
    pub(super) fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), CacheError> {
        if data.is_empty() {
            return Ok(());
        }
        let blocks = self.layout.touched_blocks(offset, data.len())?;
        let threshold = self.config.large_write_bypass_bytes as usize;
        if threshold > 0 && data.len() >= threshold {
            let mut state = self.state.lock().unwrap();
            loop {
                state.ensure_running()?;
                if blocks
                    .iter()
                    .any(|block| state.resident.load_state(block.block_index).is_some())
                {
                    break;
                }
                let result = self.submit_write(&mut state, offset, data, FlushPolicy::Immediate);
                state = self.finish_submission(state, result);
                if result == Submission::Accepted {
                    return Ok(());
                }
            }
        }
        let block_size = self.layout.block_size_usize();
        for block in blocks {
            let index = block.block_index;
            let slice = &data[block.buffer_range()];
            let mut state = self.state.lock().unwrap();
            loop {
                state.ensure_running()?;
                match state.resident.load_state(index) {
                    Some(LoadState::Ready) => {
                        state
                            .resident
                            .patch_ready_block(index, block.block_range(), slice)?;
                        state.resident.record_hit(index)?;
                        break;
                    }
                    Some(LoadState::LoadingRemote) => {
                        state = self.wait_for_state(state, WaitReason::RemoteLoad)
                    }
                    None => {
                        let policy = if slice.len() == block_size {
                            FlushPolicy::Immediate
                        } else {
                            FlushPolicy::Hold {
                                ttl: self.config.flush_merge_ttl,
                            }
                        };
                        let result = self.submit_write(
                            &mut state,
                            block.block_base + block.block_offset as u64,
                            slice,
                            policy,
                        );
                        state = self.finish_submission(state, result);
                        if result == Submission::Accepted {
                            break;
                        }
                    }
                }
            }
        }
        Ok(())
    }

    fn submit_write(
        &self,
        state: &mut CacheRuntimeState,
        start: u64,
        data: &[u8],
        policy: FlushPolicy,
    ) -> Submission {
        state.flush.try_submit(
            std::iter::once((start, data)),
            policy,
            self.config.flush_pending_limit_bytes,
        )
    }
}
