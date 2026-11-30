use crate::pre_write::{PreWriteReservation, PreWriteSnapshot};

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum ReadBlockAction {
    Copied,
    LoadRemote {
        block_index: u64,
        block_base: u64,
        /// 一次 `AtIo.read_at` 拉取的字节数；连续读时包含 readahead 窗口。
        read_len: usize,
    },
    LoadFlush {
        block_index: u64,
    },
    MaterializePreWrite {
        reservation: PreWriteReservation,
        snapshot: PreWriteSnapshot,
    },
    FlushDirtyVictim {
        block_index: u64,
    },
    Wait(WaitReason),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum WriteBlockAction {
    Patched,
    LoadFlushForInstall {
        block_index: u64,
    },
    PreWritePatched,
    /// 把 pre-write 条目的 dirty ranges 直接提交给 flush 层。
    SubmitPreWrite {
        reservation: PreWriteReservation,
        snapshot: PreWriteSnapshot,
        retry_after: bool,
    },
    /// 槽位受害者仍是 dirty；先把它提交给 flush，再重试插入。
    FlushDirtyVictim {
        block_index: u64,
    },
    Wait(WaitReason),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum BlockLocalWaitReason {
    RemoteLoadInProgress,
    PreWriteReservationInProgress,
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
