use crate::pre_write::{PreWriteDrainCause, PreWriteReservation, PreWriteSnapshot};

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum ReadBlockAction {
    Copied,
    LoadRemote { block_index: u64, block_base: u64 },
    LoadTemp { block_index: u64 },
    MaterializePreWrite {
        reservation: PreWriteReservation,
        snapshot: PreWriteSnapshot,
    },
    WriteDirtyVictimSnapshot(TempWriteReservation),
    Wait(WaitReason),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum WriteBlockAction {
    Patched,
    LoadRemote { block_index: u64, block_base: u64 },
    LoadTempForInstall { block_index: u64 },
    PreWritePatched,
    PromotePreWriteToTemp {
        reservation: PreWriteReservation,
        snapshot: PreWriteSnapshot,
    },
    DrainOldestPreWriteAndRetry {
        reservation: PreWriteReservation,
        snapshot: PreWriteSnapshot,
    },
    WriteDirtyVictimSnapshot(TempWriteReservation),
    Wait(WaitReason),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum BlockLocalWaitReason {
    SnapshotWriteInProgress,
    RemoteLoadInProgress,
    TempInstallInProgress,
    PreWriteReservationInProgress,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum ResidentAdmissionWaitReason {
    VictimTempOpInProgress,
    VictimNotReady,
    VictimHasPendingPatches,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum TempBudgetWaitReason {
    DirtyEvictionSlotsFull,
    TempIoSlotsFull,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum WaitReason {
    BlockLocal(BlockLocalWaitReason),
    ResidentAdmission(ResidentAdmissionWaitReason),
    TempBudget(TempBudgetWaitReason),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct TempWriteReservation {
    pub(crate) block_index: u64,
    pub(crate) data: Vec<u8>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum SnapshotTempWriteMode {
    BackgroundResidentSnapshot,
    ForegroundDirtyVictimEvict,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct QueuedTempWrite {
    pub(crate) reservation: TempWriteReservation,
    pub(crate) mode: SnapshotTempWriteMode,
    pub(crate) report_error: bool,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct QueuedPreWriteDrain {
    pub(crate) reservation: PreWriteReservation,
    pub(crate) snapshot: PreWriteSnapshot,
    pub(crate) cause: PreWriteDrainCause,
    pub(crate) report_error: bool,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum PrepareInsertResult {
    Reserved,
    WriteDirtyVictimSnapshot(TempWriteReservation),
    Wait(WaitReason),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum WorkerAction {
    SnapshotTempWrite(QueuedTempWrite),
    FlushTemp { block_index: u64, block_base: u64 },
    DeleteTemp { block_index: u64 },
    DrainPreWrite(QueuedPreWriteDrain),
}
