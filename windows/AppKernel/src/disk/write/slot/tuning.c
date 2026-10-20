#include "disk/write/slot/tuning.h"

#include "disk/state/state.h"

/* AIMD 与读路径同构：冲刷带回的槽数少于本次投递数，说明批比真实并发大；
   驱动在填满时回报还有排队写，才说明批小了。缓冲按最大批分配，收缩/回升
   只改每轮投递的槽数。 */
void AkDiskShrinkWriteBatchSlots(
    AK_DISK* disk,
    UINT32 observed_slot_count)
{
    LONG desired;
    LONG current;

    if (observed_slot_count == 0u) {
        return;
    }

    desired = (LONG)((observed_slot_count > (UINT32)YUMEDISK_WRITE_BATCH_MAX_SLOTS)
        ? (UINT32)YUMEDISK_WRITE_BATCH_MAX_SLOTS
        : observed_slot_count);

    current = disk->WriteBatchSlotCount;
    /* 一次最多砍一半：冲刷可能刚好逮到一个只落了一笔写的批，把批直接砍到
       1 会让下一个满批又立刻把它长回去，来回振荡。 */
    if (desired < (current / 2)) {
        desired = current / 2;
    }
    if (desired < 1) {
        desired = 1;
    }
    while ((current > desired) &&
           (InterlockedCompareExchange(&disk->WriteBatchSlotCount, desired, current) != current)) {
        current = disk->WriteBatchSlotCount;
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
    LONG desired;
    UINT64 now;

    if ((cap <= 0) || (pending_count == 0u)) {
        return;
    }

    workers = (UINT32)disk->Params.WriteWorkerCount;
    if (workers == 0u) {
        workers = 1u;
    }

    now = AkDiskProbeTicks();
    if (now < (UINT64)disk->WriteBatchGrowTick) {
        return;
    }

    current = disk->WriteBatchSlotCount;
    if ((current <= 0) || (current >= cap)) {
        return;
    }

    /* 每批槽数的目标是「全部排队写平均分给每个 worker 的批」。驱动现在把写
       轮转着投进所有已投批，只有槽数 × worker 数 ≈ offered depth 时每批才都
       能同时填满、并行完成：槽数小了装不下并发，大了就永远等不到凑满，只能
       靠冲刷超时收摊。Q8 时 pending 恰好 8，旧规则会把批长到 10 槽，每次冲刷
       才收 8 个槽，吞吐塌到每秒几百；按均分目标则保持 2 槽 × 4 批 = 8。 */
    target = (pending_count + workers - 1u) / workers;
    if (target == 0u) {
        target = 1u;
    }
    if (target > (UINT32)cap) {
        target = (UINT32)cap;
    }
    if ((LONG)target <= current) {
        return;
    }

    desired = (LONG)target;

    if (InterlockedCompareExchange(&disk->WriteBatchSlotCount, desired, current) == current) {
        InterlockedExchange64(
            &disk->WriteBatchGrowTick,
            (LONG64)(now + (AkDiskProbeTicksPerSecond() / 100u)));
    }
}

BOOLEAN AkDiskTryClaimWriteFlush(
    AK_DISK* disk)
{
    UINT64 now;
    UINT64 interval;
    LONG64 previous;

    now = AkDiskProbeTicks();
    interval = (AkDiskProbeTicksPerSecond() / 1000u) * (UINT64)AK_DISK_SLOT_ENGINE_POLL_MS;

    for (;;) {
        previous = disk->WriteFlushTick;
        if ((previous != 0) && (now < ((UINT64)previous + interval))) {
            return FALSE;
        }
        if (InterlockedCompareExchange64(&disk->WriteFlushTick, (LONG64)now, previous) == previous) {
            return TRUE;
        }
    }
}

LONG AkDiskInitialWriteBatchSlots(
    const AK_DISK_PARAMS* params)
{
    UINT32 slot_count;

    slot_count = AkDiskCeilDivU32(params->QueueDepth, params->WriteWorkerCount);
    if (slot_count == 0u) {
        slot_count = 1u;
    }
    if (slot_count > (UINT32)YUMEDISK_WRITE_BATCH_MAX_SLOTS) {
        slot_count = (UINT32)YUMEDISK_WRITE_BATCH_MAX_SLOTS;
    }

    return (LONG)slot_count;
}

#define AK_WRITE_BATCH_INITIAL_MAX_SLOTS 8u

LONG AkDiskInitialWriteBatchActiveSlots(
    const AK_DISK_PARAMS* params)
{
    LONG capacity;

    capacity = AkDiskInitialWriteBatchSlots(params);
    if (capacity > (LONG)AK_WRITE_BATCH_INITIAL_MAX_SLOTS) {
        return (LONG)AK_WRITE_BATCH_INITIAL_MAX_SLOTS;
    }

    return capacity;
}
