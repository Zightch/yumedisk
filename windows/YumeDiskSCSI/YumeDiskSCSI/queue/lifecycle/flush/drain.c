#include "drain.h"

#include "..\\..\\write\\write.h"
#include "..\\..\\..\\media\\media.h"

#define YUME_FLUSH_POLL_MS 1u

static
BOOLEAN
DiskTargetDrainedToWatermark(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 WatermarkEventId
)
{
    PYUME_DISK disk;
    KIRQL oldIrql;
    KIRQL mediaIrql;
    PLIST_ENTRY entry;
    BOOLEAN drained;

    if (TargetId >= Extension->MaxTargets) {
        return TRUE;
    }

    /* 只等编号不大于水位的写：水位之后到达的写属于下一次 flush，不能把它
       算进本次排空，否则持续写入会让 SYNCHRONIZE CACHE 永远等下去。
       批量写用 EventId，直接媒体写用 DirectSeq，两者来自同一个单调计数器。
       直写序号在写队列锁内和插入媒体队列一起完成，所以序号不大于水位的
       直写在这里一定能被看到。worker 对队头只标记 Started、拷贝完才摘除，
       正在拷贝的那一笔也还留在队列里。锁顺序固定为
       WriteQueueLock -> Media.QueueLock。 */
    drained = TRUE;
    disk = &Extension->Disk[TargetId];
    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    for (entry = disk->Queue.PendingWrites.Flink;
         entry != &disk->Queue.PendingWrites;
         entry = entry->Flink) {
        PYUME_WRITE_REQUEST request;

        request = CONTAINING_RECORD(entry, YUME_WRITE_REQUEST, Link);
        if (request->EventId <= WatermarkEventId) {
            drained = FALSE;
            break;
        }
    }

    if (drained) {
        KeAcquireSpinLock(&disk->Media.QueueLock, &mediaIrql);
        for (entry = disk->Media.Queue.Flink;
             entry != &disk->Media.Queue;
             entry = entry->Flink) {
            PYUME_MEDIA_REQUEST request;

            request = CONTAINING_RECORD(entry, YUME_MEDIA_REQUEST, Link);
            if (request->Write && request->DirectSeq <= WatermarkEventId) {
                drained = FALSE;
                break;
            }
        }
        KeReleaseSpinLock(&disk->Media.QueueLock, mediaIrql);
    }

    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
    return drained;
}

static
BOOLEAN
DiskFlushTargetDrained(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 WatermarkEventId
)
{
    ULONG index;

    if (TargetId != YUME_FLUSH_ALL_TARGETS) {
        return DiskTargetDrainedToWatermark(Extension, TargetId, WatermarkEventId);
    }

    for (index = 0; index < Extension->MaxTargets; ++index) {
        if (!DiskTargetDrainedToWatermark(Extension, index, WatermarkEventId)) {
            return FALSE;
        }
    }

    return TRUE;
}

BOOLEAN
DiskWaitFlushDrained(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 WatermarkEventId,
    _In_ ULONG TimeoutMs
)
{
    LARGE_INTEGER interval;
    ULONG waitedMs;

    interval.QuadPart = -(LONGLONG)YUME_FLUSH_POLL_MS * 10000;
    waitedMs = 0;
    while (!DiskFlushTargetDrained(Extension, TargetId, WatermarkEventId)) {
        if (InterlockedCompareExchange(&Extension->FlushStop, 1, 1) == 1) {
            return FALSE;
        }
        if (waitedMs >= TimeoutMs) {
            return FALSE;
        }
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
        waitedMs += YUME_FLUSH_POLL_MS;
    }

    return TRUE;
}
