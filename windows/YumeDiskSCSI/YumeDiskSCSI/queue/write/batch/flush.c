#include "..\\internal.h"

/* 把该 target 上所有已填过数据的批提前收回：应用在窗口里等不到满批时调用。
   一个槽都没填的批留在原地，它没有东西可报，拆掉只会让到达的写暂时无处可放。 */
VOID
DiskFlushWriteBatches(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    PYUME_DISK_QUEUE_STATE queue;
    LIST_ENTRY batches;
    PLIST_ENTRY entry;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    disk = &extension->Disk[TargetId];
    queue = &disk->Queue;
    InitializeListHead(&batches);

    KeAcquireSpinLock(&queue->WriteQueueLock, &oldIrql);
    entry = queue->PostedWriteBatches.Flink;
    while (entry != &queue->PostedWriteBatches) {
        PLIST_ENTRY next;
        PYUME_WRITE_BATCH batch;

        next = entry->Flink;
        batch = CONTAINING_RECORD(entry, YUME_WRITE_BATCH, Link);
        if (batch->NextSlot != 0) {
            if (batch->InFlight == 0) {
                RemoveEntryList(&batch->Link);
                InsertTailList(&batches, &batch->Link);
            } else {
                /* 还有 payload 在写：标记一下，最后一个写完的排水调用收摊。 */
                batch->FlushRequested = TRUE;
            }
        }
        entry = next;
    }
    KeReleaseSpinLock(&queue->WriteQueueLock, oldIrql);

    while (!IsListEmpty(&batches)) {
        PYUME_WRITE_BATCH batch;

        batch = CONTAINING_RECORD(RemoveHeadList(&batches), YUME_WRITE_BATCH, Link);
        DiskCompleteWriteBatch(
            DeviceExtension,
            batch,
            batch->NextSlot,
            0u,
            STATUS_SUCCESS);
    }
}
