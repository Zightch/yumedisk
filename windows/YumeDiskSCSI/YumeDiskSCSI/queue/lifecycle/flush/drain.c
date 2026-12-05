#include "drain.h"

#include "..\\..\\write\\write.h"
#include "..\\..\\..\\media\\media.h"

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

/* 等水位之前的写被应用的 ack 结算。30 秒 / 5 秒是发给应用的协议预算：
   推进这一段的最后一环是宿主回 ack，驱动无法替它 ack，所以发起方必须给
   自己一个确定结果，到点按失败完成。预算之内的推进不再轮询：
   - 应用 ack 到达后，结算点（DiskSettleWriteAckRange、媒体 worker 的
     完成路径、target 结算）在持有队列锁时 SetEvent(FlushProgressEvent)；
   - 等待方先清事件、再检查谓词、再按剩余预算等待。若检查时仍有写没排空，
     它离开队列时的 SetEvent 一定排在这次清除之后，不会丢掉唤醒；
   - FlushStop 由停止路径在 FlushLock 内置位并同时 SetEvent，因此卸载不必
     等满一个预算窗口。
   TimeoutMs 保留：到点是确定结果，不是对下游的猜测。 */
BOOLEAN
DiskWaitFlushDrained(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 WatermarkEventId,
    _In_ ULONG TimeoutMs
)
{
    LONGLONG deadline;

    deadline = (LONGLONG)KeQueryInterruptTime() +
        ((LONGLONG)TimeoutMs * 10000);

    for (;;) {
        LARGE_INTEGER timeout;
        LONGLONG remaining;

        KeClearEvent(&Extension->FlushProgressEvent);
        if (DiskFlushTargetDrained(Extension, TargetId, WatermarkEventId)) {
            return TRUE;
        }
        if (InterlockedCompareExchange(&Extension->FlushStop, 1, 1) == 1) {
            return FALSE;
        }

        remaining = deadline - (LONGLONG)KeQueryInterruptTime();
        if (remaining <= 0) {
            return FALSE;
        }
        timeout.QuadPart = -remaining;
        (VOID)KeWaitForSingleObject(
            &Extension->FlushProgressEvent,
            Executive,
            KernelMode,
            FALSE,
            &timeout);
    }
}
