#include "data/tuning.h"

#include <stdio.h>

volatile LONG g_AkProbeEnabled;
static UINT64 now_ms = 1000u;

UINT64 AkTickMs(void)
{
    return now_ms;
}

static int TestScheduling(void)
{
    AK_DISK disk = {0};
    DWORD wait_ms = AK_SLOT_POLL_MS;
    const DWORD waits[] = { 20, 40, 80, 100, 100 };
    size_t i;

    for (i = 0; i < sizeof(waits) / sizeof(waits[0]); ++i) {
        wait_ms = AkBackoffWait(wait_ms);
        if (wait_ms != waits[i]) {
            fprintf(stderr, "backoff step %zu returned %lu ms\n", i, wait_ms);
            return 1;
        }
    }
    if (AkBatchSlotCount(0, 8) != 1 || AkBatchSlotCount(4, 8) != 4 ||
        AkBatchSlotCount(12, 8) != 8 || AkBatchSlotCount(2, 1) != 1) {
        return 1;
    }
    if (AkBatchCapacity(1, 8, 64) != 1 || AkBatchCapacity(17, 4, 64) != 5 ||
        AkBatchCapacity(1024, 2, 64) != 64 || AkBatchCapacity(16, 2, 8) != 8) {
        return 1;
    }
    if (!AkRetryReady(0) || !AkRetryReady(now_ms) || AkRetryReady(now_ms + 1)) {
        return 1;
    }

    /* 同一时刻各允许一个读线程和一个写线程冲刷，两个方向互不阻塞。 */
    if (!AkBatchTryClaimFlush(&disk.ReadBatch) || AkBatchTryClaimFlush(&disk.ReadBatch) ||
        !AkBatchTryClaimFlush(&disk.WriteBatch) || AkBatchTryClaimFlush(&disk.WriteBatch)) {
        return 1;
    }
    now_ms += AK_SLOT_FLUSH_INTERVAL_MS - 1u;
    if (AkBatchTryClaimFlush(&disk.ReadBatch) || AkBatchTryClaimFlush(&disk.WriteBatch)) {
        return 1;
    }
    now_ms += 1u;
    return (!AkBatchTryClaimFlush(&disk.ReadBatch) || !AkBatchTryClaimFlush(&disk.WriteBatch));
}

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static int TestAdjustment(void)
{
    AK_DISK disk = {0};
    disk.Params.ReadWorkerCount = disk.Params.WriteWorkerCount = 4;
    disk.ReadBatch.Active = disk.WriteBatch.Active = 2;
    g_AkProbeEnabled = 1;

    AkTuneReadBatch(&disk, AkBatchGrow, 16, 2, 3);
    AkTuneWriteBatch(&disk, AkBatchGrow, 16, 2, 3);
    CHECK(disk.ReadBatch.Active == 2 && disk.WriteBatch.Active == 2);
    CHECK(!disk.ReadBatch.GrowTick && !disk.WriteBatch.GrowTick);
    AkTuneReadBatch(&disk, AkBatchGrow, 16, 2, 9);
    AkTuneWriteBatch(&disk, AkBatchGrow, 16, 2, 9);
    CHECK(disk.ReadBatch.Active == 5 && disk.WriteBatch.Active == 5);
    CHECK(disk.WriteProbe.Grow == 1);

    disk.Params.ReadWorkerCount = disk.Params.WriteWorkerCount = 1;
    now_ms += AK_SLOT_GROW_COOLDOWN_MS - 1;
    AkTuneReadBatch(&disk, AkBatchGrow, 16, 5, MAXDWORD);
    AkTuneWriteBatch(&disk, AkBatchGrow, 16, 5, MAXDWORD);
    CHECK(disk.ReadBatch.Active == 5 && disk.WriteBatch.Active == 5);
    ++now_ms;
    AkTuneReadBatch(&disk, AkBatchGrow, 16, 5, MAXDWORD);
    AkTuneWriteBatch(&disk, AkBatchGrow, 16, 5, MAXDWORD);
    CHECK(disk.ReadBatch.Active == 16 && disk.WriteBatch.Active == 16);
    CHECK(disk.WriteProbe.Grow == 2);
    AkTuneReadBatch(&disk, AkBatchShrink, 16, 3, 0);
    AkTuneWriteBatch(&disk, AkBatchShrink, 16, 3, 0);
    CHECK(disk.ReadBatch.Active == 3 && disk.WriteBatch.Active == 8);
    AkTuneWriteBatch(&disk, AkBatchShrink, 16, 9, 0);
    CHECK(disk.WriteBatch.Active == 8 && disk.WriteProbe.Shrink == 2);
    g_AkProbeEnabled = 0;
    AkTuneWriteBatch(&disk, AkBatchShrink, 16, 6, 0);
    CHECK(disk.WriteBatch.Active == 6 && disk.WriteProbe.Shrink == 2);
    return 0;
}

int main(void)
{
    /* 同一批上下文连续投递 8 个槽，检查每轮的决策和保留的计数。 */
    static const struct {
        UINT32 filled;
        UINT32 pending;
        BOOLEAN idle;
        AK_BATCH_ADJUSTMENT expected;
        UINT32 streak;
    } rounds[] = {
        { 3, 0, FALSE, AkBatchKeep,   1 },
        { 0, 8, FALSE, AkBatchKeep,   1 },
        { 2, 0, TRUE,  AkBatchKeep,   1 },
        { 4, 0, FALSE, AkBatchKeep,   2 },
        { 5, 0, FALSE, AkBatchShrink, 3 },
        { 1, 0, FALSE, AkBatchShrink, 4 },
        { 8, 7, FALSE, AkBatchKeep,   0 },
        { 7, 9, FALSE, AkBatchKeep,   1 },
        { 8, 8, TRUE,  AkBatchGrow,   0 },
        { 8, 9, FALSE, AkBatchGrow,   0 }
    };
    UINT32 streak = 0u;
    size_t i;

    for (i = 0; i < sizeof(rounds) / sizeof(rounds[0]); ++i) {
        AK_BATCH_ADJUSTMENT actual = AkBatchRecordFill(
            8u, rounds[i].filled, rounds[i].pending, rounds[i].idle, &streak);
        if ((actual != rounds[i].expected) || (streak != rounds[i].streak)) {
            fprintf(stderr, "round %zu: adjustment=%d streak=%u\n", i + 1, actual, streak);
            return 1;
        }
    }
    return TestScheduling() || TestAdjustment();
}
