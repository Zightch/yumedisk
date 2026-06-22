use std::ops::Range;

use crate::cache::{TempLifecycle, TempOpKind};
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
    pub has_resident_temp: bool,
    pub resident_temp_lifecycle: Option<TempLifecycle>,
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
pub struct SpilledDirtySnapshot {
    pub block_index: u64,
    pub valid_len: usize,
    pub lifecycle: TempLifecycle,
    pub reader_count: usize,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ActiveTempOpKindSnapshot {
    SnapshotWrite,
    Flush,
    Delete,
}

impl From<TempOpKind> for ActiveTempOpKindSnapshot {
    fn from(value: TempOpKind) -> Self {
        match value {
            TempOpKind::SnapshotWrite => Self::SnapshotWrite,
            TempOpKind::Flush => Self::Flush,
            TempOpKind::Delete => Self::Delete,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PreWriteLifecycleSnapshot {
    OpenPartial,
    FullPendingPromote,
    ReservedForReadMaterialize,
    ReservedForTempDrain,
}

impl From<PreWriteLifecycle> for PreWriteLifecycleSnapshot {
    fn from(value: PreWriteLifecycle) -> Self {
        match value {
            PreWriteLifecycle::OpenPartial => Self::OpenPartial,
            PreWriteLifecycle::FullPendingPromote => Self::FullPendingPromote,
            PreWriteLifecycle::ReservedForReadMaterialize => Self::ReservedForReadMaterialize,
            PreWriteLifecycle::ReservedForTempDrain => Self::ReservedForTempDrain,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ActiveTempOpSnapshot {
    pub block_index: u64,
    pub kind: ActiveTempOpKindSnapshot,
    pub claims_new_live_slot: bool,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct PreWriteSnapshot {
    pub block_index: u64,
    pub valid_len: usize,
    pub lifecycle: PreWriteLifecycleSnapshot,
    pub is_full_block: bool,
    pub has_reservation: bool,
}

#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct CacheSnapshot {
    pub resident: ResidentSnapshot,
    pub pre_write: Vec<PreWriteSnapshot>,
    pub spilled_dirty: Vec<SpilledDirtySnapshot>,
    pub active_temp_ops: Vec<ActiveTempOpSnapshot>,
    pub active_temp_blocks: Vec<u64>,
    pub temp_installing_blocks: Vec<u64>,
    pub foreground_dirty_eviction_waiters: usize,
    pub stop_requested: bool,
}
