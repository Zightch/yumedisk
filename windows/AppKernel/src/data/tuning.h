#pragma once

#include "disk/disk.h"

#define AK_SLOT_POLL_MS 10u
#define AK_SLOT_IDLE_POLL_MAX_MS 100u
#define AK_SLOT_FLUSH_INTERVAL_MS 10u
#define AK_SLOT_GROW_COOLDOWN_MS 10u

static __inline BOOLEAN AkRetryReady(UINT64 retry_tick)
{
    return (retry_tick == 0ull) || (AkTickMs() >= retry_tick);
}

static __inline UINT32 AkBatchSlotCount(UINT32 active, UINT32 capacity)
{
    if (active == 0u) {
        active = 1u;
    }
    return active > capacity ? capacity : active;
}

static __inline UINT32 AkBatchCapacity(UINT32 depth, UINT32 workers, UINT32 limit)
{
    return AkBatchSlotCount(AkCeilDivU32(depth, workers), limit);
}

static __inline DWORD AkBackoffWait(DWORD wait_ms)
{
    if (wait_ms >= AK_SLOT_IDLE_POLL_MAX_MS) {
        return wait_ms;
    }
    wait_ms *= 2u;
    return (wait_ms > AK_SLOT_IDLE_POLL_MAX_MS) ? AK_SLOT_IDLE_POLL_MAX_MS : wait_ms;
}

typedef enum AK_BATCH_ADJUSTMENT {
    AkBatchKeep,
    AkBatchShrink,
    AkBatchGrow
} AK_BATCH_ADJUSTMENT;

/* 空批和空闲时冲刷的部分批都不计入连续次数，只有满批会清零。 */
static __inline AK_BATCH_ADJUSTMENT AkBatchRecordFill(
    UINT32 posted_count,
    UINT32 filled_count,
    UINT32 pending_count,
    BOOLEAN idle,
    UINT32* partial_flush_streak)
{
    if (filled_count == 0u) {
        return AkBatchKeep;
    }
    if (filled_count < posted_count) {
        if (idle) {
            return AkBatchKeep;
        }
        *partial_flush_streak += 1u;
        return (*partial_flush_streak >= 3u) ? AkBatchShrink : AkBatchKeep;
    }

    *partial_flush_streak = 0u;
    return (pending_count >= posted_count) ? AkBatchGrow : AkBatchKeep;
}

BOOLEAN AkBatchTryClaimFlush(AK_BATCH_TUNING* batch);

void AkTuneReadBatch(AK_DISK* disk, AK_BATCH_ADJUSTMENT adjustment,
    UINT32 cap, UINT32 filled, UINT32 pending);
void AkTuneWriteBatch(AK_DISK* disk, AK_BATCH_ADJUSTMENT adjustment,
    UINT32 cap, UINT32 filled, UINT32 pending);
