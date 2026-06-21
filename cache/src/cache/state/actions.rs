#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum ReadBlockAction {
    Copied,
    LoadRemote { block_index: u64, block_base: u64 },
    LoadTemp { block_index: u64 },
    WriteDirtyVictimSnapshot(TempWriteReservation),
    Wait(WaitReason),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum WriteBlockAction {
    Patched,
    LoadRemote { block_index: u64, block_base: u64 },
    LoadTempForInstall { block_index: u64 },
    WriteDirtyVictimSnapshot(TempWriteReservation),
    Wait(WaitReason),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum WaitReason {
    Generic,
    DirtyEvictionTempSlot,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct TempWriteReservation {
    pub(crate) block_index: u64,
    pub(crate) data: Vec<u8>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum PrepareInsertResult {
    Reserved,
    WriteDirtyVictimSnapshot(TempWriteReservation),
    Wait(WaitReason),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum WorkerAction {
    SnapshotTempWrite(TempWriteReservation),
    FlushTemp { block_index: u64, block_base: u64 },
    DeleteTemp { block_index: u64 },
}
