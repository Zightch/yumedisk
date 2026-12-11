#include "data/tuning.h"

void AkDiskShrinkReadBatchSlots(
    AK_DISK* disk,
    UINT32 observed_slot_count)
{
    LONG desired;
    LONG current;

    if ((disk == NULL) || (observed_slot_count == 0u)) {
        return;
    }

    desired = (LONG)((observed_slot_count > (UINT32)YUMEDISK_READ_BATCH_MAX_SLOTS)
        ? (UINT32)YUMEDISK_READ_BATCH_MAX_SLOTS
        : observed_slot_count);

    current = AkAtomicRead(&disk->ReadBatchActive);
    while ((current > desired) &&
           (InterlockedCompareExchange(&disk->ReadBatchActive, desired, current) != current)) {
        current = AkAtomicRead(&disk->ReadBatchActive);
    }
}

void AkDiskGrowReadBatchSlots(
    AK_DISK* disk,
    LONG cap,
    UINT32 pending_count)
{
    UINT32 workers;
    UINT32 backlog_per_worker;
    LONG current;
    LONG desired;
    UINT64 now;

    if ((disk == NULL) || (cap <= 0) || (pending_count == 0u)) {
        return;
    }

    workers = disk->ReadWorkerCount;
    if (workers == 0u) {
        workers = 1u;
    }
    if (pending_count < workers) {
        return;
    }

    backlog_per_worker = AkCeilDivU32(pending_count, workers);
    now = AkTickMs();
    if (now < AkAtomicRead64(&disk->ReadGrowTick)) {
        return;
    }

    current = AkAtomicRead(&disk->ReadBatchActive);
    if ((current <= 0) || (current >= cap)) {
        return;
    }

    desired = current + (LONG)backlog_per_worker;
    if (desired > cap) {
        desired = cap;
    }

    if (InterlockedCompareExchange(&disk->ReadBatchActive, desired, current) == current) {
        AkAtomicSet64(
            &disk->ReadGrowTick,
            (LONG64)(now + AK_SLOT_GROW_COOLDOWN_MS));
    }
}

BOOLEAN AkDiskTryClaimReadFlush(
    AK_DISK* disk)
{
    UINT64 now;
    LONG64 previous;

    if (disk == NULL) {
        return FALSE;
    }

    now = AkTickMs();
    for (;;) {
        previous = (LONG64)AkAtomicRead64(&disk->ReadFlushTick);
        if ((previous != 0) &&
            (now < ((UINT64)previous + AK_SLOT_FLUSH_INTERVAL_MS))) {
            return FALSE;
        }
        if (InterlockedCompareExchange64(
                &disk->ReadFlushTick,
                (LONG64)now,
                previous) == previous) {
            return TRUE;
        }
    }
}

void AkDiskShrinkWriteBatchSlots(
    AK_DISK* disk,
    UINT32 observed_slot_count)
{
    LONG desired;
    LONG current;

    if ((disk == NULL) || (observed_slot_count == 0u)) {
        return;
    }

    desired = (LONG)((observed_slot_count > (UINT32)YUMEDISK_WRITE_BATCH_MAX_SLOTS)
        ? (UINT32)YUMEDISK_WRITE_BATCH_MAX_SLOTS
        : observed_slot_count);

    current = AkAtomicRead(&disk->WriteBatchActive);
    if (desired < (current / 2)) {
        desired = current / 2;
    }
    if (desired < 1) {
        desired = 1;
    }

    while ((current > desired) &&
           (InterlockedCompareExchange(&disk->WriteBatchActive, desired, current) != current)) {
        current = AkAtomicRead(&disk->WriteBatchActive);
    }
    if (AkProbeEnabled()) {
        (void)InterlockedIncrement64(&disk->StagingProbeWriteShrink);
    }
}

void AkDiskGrowWriteBatchSlots(
    AK_DISK* disk,
    LONG cap,
    UINT32 pending_count)
{
    UINT32 workers;
    UINT32 target;
    LONG current;
    UINT64 now;

    if ((disk == NULL) || (cap <= 0) || (pending_count == 0u)) {
        return;
    }

    workers = disk->WriteWorkerCount;
    if (workers == 0u) {
        workers = 1u;
    }

    now = AkTickMs();
    if (now < AkAtomicRead64(&disk->WriteGrowTick)) {
        return;
    }

    current = AkAtomicRead(&disk->WriteBatchActive);
    if ((current <= 0) || (current >= cap)) {
        return;
    }

    target = AkCeilDivU32(pending_count, workers);
    if (target == 0u) {
        target = 1u;
    }
    if (target > (UINT32)cap) {
        target = (UINT32)cap;
    }
    if ((LONG)target <= current) {
        return;
    }

    if (InterlockedCompareExchange(
            &disk->WriteBatchActive,
            (LONG)target,
            current) == current) {
        AkAtomicSet64(
            &disk->WriteGrowTick,
            (LONG64)(now + AK_SLOT_GROW_COOLDOWN_MS));
        if (AkProbeEnabled()) {
            (void)InterlockedIncrement64(&disk->StagingProbeWriteGrow);
        }
    }
}

BOOLEAN AkDiskTryClaimWriteFlush(
    AK_DISK* disk)
{
    UINT64 now;
    LONG64 previous;

    if (disk == NULL) {
        return FALSE;
    }

    now = AkTickMs();
    for (;;) {
        previous = (LONG64)AkAtomicRead64(&disk->WriteFlushTick);
        if ((previous != 0) &&
            (now < ((UINT64)previous + AK_SLOT_FLUSH_INTERVAL_MS))) {
            return FALSE;
        }
        if (InterlockedCompareExchange64(
                &disk->WriteFlushTick,
                (LONG64)now,
                previous) == previous) {
            return TRUE;
        }
    }
}
