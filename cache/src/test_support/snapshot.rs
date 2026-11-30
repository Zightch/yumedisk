use std::ops::Range;

use crate::pre_write::PreWriteLifecycle;
use crate::resident::{LoadState, QueueRef};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum QueueKindSnapshot {
    Fifo,
    Lru,
}

impl From<QueueRef> for QueueKindSnapshot {
    fn from(value: QueueRef) -> Self {
        match value {
            QueueRef::Fifo(_) => Self::Fifo,
            QueueRef::Lru(_) => Self::Lru,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LoadStateSnapshot {
    LoadingRemote,
    Ready,
}

impl From<LoadState> for LoadStateSnapshot {
    fn from(value: LoadState) -> Self {
        match value {
            LoadState::LoadingRemote => Self::LoadingRemote,
            LoadState::Ready => Self::Ready,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ResidentBlockSnapshot {
    pub block_index: u64,
    pub queue: QueueKindSnapshot,
    pub load_state: LoadStateSnapshot,
    pub dirty_ranges: Vec<Range<usize>>,
    pub pending_patch_count: usize,
    pub valid_len: usize,
}

#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct ResidentSnapshot {
    pub fifo_order: Vec<u64>,
    pub lru_order: Vec<u64>,
    pub blocks: Vec<ResidentBlockSnapshot>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PreWriteLifecycleSnapshot {
    OpenPartial,
    FullPendingPromote,
    ReservedForReadMaterialize,
    ReservedForFlush,
}

impl From<PreWriteLifecycle> for PreWriteLifecycleSnapshot {
    fn from(value: PreWriteLifecycle) -> Self {
        match value {
            PreWriteLifecycle::OpenPartial => Self::OpenPartial,
            PreWriteLifecycle::FullPendingPromote => Self::FullPendingPromote,
            PreWriteLifecycle::ReservedForReadMaterialize => Self::ReservedForReadMaterialize,
            PreWriteLifecycle::ReservedForFlushSubmit => Self::ReservedForFlush,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct PreWriteSnapshot {
    pub block_index: u64,
    pub valid_len: usize,
    pub lifecycle: PreWriteLifecycleSnapshot,
    pub is_full_block: bool,
    pub has_reservation: bool,
}

/// flush 层的一个范围；`inflight=true` 表示正在写远端。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct FlushRangeSnapshot {
    pub start: u64,
    pub len: usize,
    pub inflight: bool,
}

#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct CacheSnapshot {
    pub resident: ResidentSnapshot,
    pub pre_write: Vec<PreWriteSnapshot>,
    pub flush_ranges: Vec<FlushRangeSnapshot>,
    pub force_flush_requested: bool,
    pub stop_requested: bool,
}
