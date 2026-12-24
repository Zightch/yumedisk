use crate::CacheError;
use crate::flush::FlushState;
use crate::resident::TwoQueueResident;

#[derive(Debug)]
pub(super) struct CacheRuntimeState {
    pub(super) resident: TwoQueueResident,
    /// 已提交写回的范围；尚未交接的脏字节仍由 resident 持有。
    pub(super) flush: FlushState,
    pub(super) force_flush_requested: bool,
    pub(super) stop_requested: bool,
    pub(super) readahead: Readahead,
}

impl CacheRuntimeState {
    pub(super) fn new(resident: TwoQueueResident) -> Self {
        Self {
            resident,
            flush: FlushState::default(),
            force_flush_requested: false,
            stop_requested: false,
            readahead: Readahead::default(),
        }
    }

    /// 脏块在持锁期间整批交接。若受阻，等待方下次必须重新选择并借用最新数据。
    pub(super) fn submit_dirty(
        &mut self,
        index: u64,
        base: u64,
        config: &crate::CacheConfig,
    ) -> Result<crate::flush::Submission, CacheError> {
        let ranges = self.resident.dirty_ranges(index, base)?;
        let result = self.flush.try_submit(
            ranges,
            crate::flush::FlushPolicy::Hold {
                ttl: config.flush_merge_ttl,
            },
            config.flush_pending_limit_bytes,
        );
        if result == crate::flush::Submission::Accepted {
            self.resident.clear_dirty_ranges(index)?;
        }
        Ok(result)
    }

    pub(super) fn has_dirty_data(&self) -> bool {
        !self.flush.is_idle() || self.resident.has_dirty_blocks()
    }

    pub(super) fn dirty_block_count(&self, block_size: u64) -> usize {
        let mut blocks = self.flush.covered_blocks(block_size);
        blocks.extend(self.resident.dirty_block_indices());
        blocks.len()
    }

    pub(super) fn is_quiescent(&self) -> bool {
        if self.stop_requested || !self.flush.is_idle() {
            return false;
        }

        self.resident.is_quiescent()
    }

    pub(super) fn ensure_running(&self) -> Result<(), CacheError> {
        if self.stop_requested {
            return Err(CacheError::Stopped);
        }
        Ok(())
    }
}

/// 只有单块远端缺失才推进窗口；预取命中和跨度读不打断连续性。
#[derive(Default, Debug)]
pub(super) struct Readahead {
    frontier: Option<u64>,
    run: u8,
}

impl Readahead {
    pub(super) fn window(&mut self, base: u64, block: usize, limit: usize) -> usize {
        if limit <= block {
            return block;
        }
        self.run = if self.frontier == Some(base) {
            (self.run + 1).min(3)
        } else {
            1
        };
        let window = match self.run {
            1 => block,
            2 => block.saturating_mul(4).min(limit),
            _ => limit,
        };
        self.frontier = base.checked_add(window as u64);
        if self.frontier.is_some() {
            window
        } else {
            block
        }
    }
}
