use std::ops::Range;

use crate::flush::FlushPolicy;

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum ReadBlockAction {
    Copied,
    LoadRemote {
        block_index: u64,
        block_base: u64,
        /// 一次 `AtIo.read_at` 拉取的字节数；连续读时包含 readahead 窗口。
        read_len: usize,
    },
    /// resident miss 且 flush 覆盖该块：由 flush 给出块的权威视图。
    LoadFlush {
        block_index: u64,
    },
    FlushDirtyVictim {
        block_index: u64,
    },
    Wait(WaitReason),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum WriteBlockAction {
    Patched,
    /// resident miss：把本次写的实际字节范围直接提交给 flush。
    SubmitFlush {
        block_base: u64,
        /// 块内字节范围。
        range: Range<usize>,
        policy: FlushPolicy,
    },
    Wait(WaitReason),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum BlockLocalWaitReason {
    RemoteLoadInProgress,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum ResidentAdmissionWaitReason {
    VictimNotReady,
    VictimHasPendingPatches,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum WaitReason {
    BlockLocal(BlockLocalWaitReason),
    ResidentAdmission(ResidentAdmissionWaitReason),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum PrepareInsertResult {
    Reserved,
    FlushDirtyVictim { block_index: u64 },
    Wait(WaitReason),
}
