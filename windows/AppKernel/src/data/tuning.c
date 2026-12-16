#include "data/tuning.h"

BOOLEAN AkBatchTryClaimFlush(AK_BATCH_TUNING* batch)
{
    volatile LONG64* last_flush_tick = &batch->FlushTick;
    UINT64 now = AkTickMs();
    LONG64 previous;

    for (;;) {
        previous = (LONG64)AkAtomicRead64(last_flush_tick);
        if ((previous != 0) &&
            (now < ((UINT64)previous + AK_SLOT_FLUSH_INTERVAL_MS))) {
            return FALSE;
        }
        if (InterlockedCompareExchange64(last_flush_tick, (LONG64)now, previous) == previous) {
            return TRUE;
        }
    }
}

static void AkShrinkBatch(AK_BATCH_TUNING* batch, LONG desired, LONG current)
{
    while (current > desired) {
        LONG observed = AkAtomicCas(&batch->Active, desired, current);
        if (observed == current) {
            return;
        }
        current = observed;
    }
}

/* Pending counts only work still waiting for slots. */
static BOOLEAN AkGrowBatch(AK_BATCH_TUNING* batch, UINT32 workers, UINT32 cap, UINT32 pending)
{
    LONG current = AkAtomicRead(&batch->Active);
    UINT64 target;
    if (!workers || pending < workers || current <= 0) return FALSE;
    target = (UINT64)current + AkCeilDivU32(pending, workers);
    UINT64 now = AkTickMs();
    LONG desired = (LONG)((target > cap) ? cap : target);
    if (desired <= current || now < AkAtomicRead64(&batch->GrowTick)) {
        return FALSE;
    }
    if (AkAtomicCas(&batch->Active, desired, current) != current) {
        return FALSE;
    }
    AkAtomicSet64(&batch->GrowTick, (LONG64)(now + AK_SLOT_GROW_COOLDOWN_MS));
    return TRUE;
}

void AkTuneReadBatch(AK_DISK* disk, AK_BATCH_ADJUSTMENT adjustment,
    UINT32 cap, UINT32 filled, UINT32 pending)
{
    AK_BATCH_TUNING* batch = &disk->ReadBatch;
    if (adjustment == AkBatchShrink && filled != 0u) {
        AkShrinkBatch(batch, (LONG)filled, AkAtomicRead(&batch->Active));
    } else if (adjustment == AkBatchGrow) {
        (void)AkGrowBatch(batch, disk->Params.ReadWorkerCount, cap, pending);
    }
}

void AkTuneWriteBatch(AK_DISK* disk, AK_BATCH_ADJUSTMENT adjustment,
    UINT32 cap, UINT32 filled, UINT32 pending)
{
    AK_BATCH_TUNING* batch = &disk->WriteBatch;
    if (adjustment == AkBatchShrink && filled != 0u) {
        LONG current = AkAtomicRead(&batch->Active);
        LONG desired = (LONG)filled;
        AkShrinkBatch(batch, desired < current / 2 ? current / 2 : desired, current);
        if (AkProbeEnabled()) {
            (void)InterlockedIncrement64(&disk->WriteProbe.Shrink);
        }
    } else if (adjustment == AkBatchGrow) {
        if (AkGrowBatch(batch, disk->Params.WriteWorkerCount, cap, pending) && AkProbeEnabled()) {
            (void)InterlockedIncrement64(&disk->WriteProbe.Grow);
        }
    }
}
