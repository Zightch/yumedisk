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

static BOOLEAN AkGrowBatch(AK_BATCH_TUNING* batch, LONG current, UINT32 cap, UINT64 target)
{
    UINT64 now = AkTickMs();
    LONG desired = (LONG)((target > cap) ? cap : target);
    if (current <= 0 || desired <= current || now < AkAtomicRead64(&batch->GrowTick)) {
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
        /* 读按每线程积压量增配，先以 64 位相加再按容量截断。 */
        UINT32 workers = disk->Params.ReadWorkerCount ? disk->Params.ReadWorkerCount : 1u;
        if (pending >= workers) {
            LONG current = AkAtomicRead(&batch->Active);
            UINT64 target = (UINT64)current + AkCeilDivU32(pending, workers);
            (void)AkGrowBatch(batch, current, cap, target);
        }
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
        /* 写直接以每线程积压量为目标，只有实际增长才计数。 */
        UINT32 workers = disk->Params.WriteWorkerCount ? disk->Params.WriteWorkerCount : 1u;
        UINT32 target = AkCeilDivU32(pending, workers);
        if (AkGrowBatch(batch, AkAtomicRead(&batch->Active), cap, target) && AkProbeEnabled()) {
            (void)InterlockedIncrement64(&disk->WriteProbe.Grow);
        }
    }
}
