#include "internal.h"

/* 写批入口：先校验边界，再按「结算 ACK → 冲刷或投递新批」的顺序推进。
   结算和投递的实现分别在 ack/ 与 batch/，这里只负责分派。 */
NTSTATUS
DiskHandleWriteBatchIoctl(
    _In_ PVOID DeviceExtension,
    _In_ const YUME_SLOT_OWNER* Owner,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PDEVICE_CONTEXT extension;
    PYUMEDISK_WRITE_BATCH request;
    PYUME_DISK disk;
    PYUMEDISK_WRITE_BATCH_RESULT result;
    UINT64 required;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (Message->Header.TargetId >= extension->MaxTargets ||
        !DiskIsUsableTargetId(Message->Header.TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    request = (PYUMEDISK_WRITE_BATCH)Message->Payload;
    if (request->KernelVa == 0ull ||
        request->SlotCount > YUMEDISK_WRITE_BATCH_MAX_SLOTS ||
        request->AckCount > YUMEDISK_WRITE_BATCH_MAX_ACKS ||
        Message->Header.PayloadLength <
            (ULONG)YUMEDISK_WRITE_BATCH_REQUEST_SIZE(request->AckCount)) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Capacity is the output buffer the proxy handed over, not anything in the
       message; the input side is bounded by PayloadLength above. */
    required = YUMEDISK_WRITE_BATCH_SIZE(request->SlotCount, request->SlotCapacity);
    if (required > (UINT64)request->Capacity) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    disk = &extension->Disk[Message->Header.TargetId];
    if (!DiskIsPresent(disk) || !disk->Configured) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    /* 结果头写在应用的输出缓冲里：直连端点上 KernelVa 是提交进程的用户
       地址，失效时按缓冲错误返回，不让缺页进蓝屏。这一步在结算 ACK 之前，
       失败时这次提交没有改动任何队列状态。 */
    result = (PYUMEDISK_WRITE_BATCH_RESULT)(ULONG_PTR)request->KernelVa;
    __try {
        result->FilledCount = 0;
        result->PendingWriteCount = 0;
        result->AckFailureCount = 0;
        result->AckFailureStatus = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_USER_BUFFER;
    }

    /* Settle the acks this poster carried before posting its new slots, the
       same order the read batch uses. The SRBs they complete are released
       outside the queue lock, before the batch is inserted. */
    if (request->AckCount != 0u) {
        DiskSettleWriteAckList(
            extension,
            disk,
            (const YUMEDISK_WRITE_ACK_RANGE*)(request + 1),
            request->AckCount,
            result);
    }

    if (request->SlotCount == 0) {
        DiskFlushWriteBatches(DeviceExtension, (UCHAR)Message->Header.TargetId);
        return STATUS_SUCCESS;
    }

    if (Message->Header.TxId == 0ull ||
        request->SlotCapacity < (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }

    return DiskPostWriteBatch(
        DeviceExtension,
        Owner,
        request,
        (UCHAR)Message->Header.TargetId,
        Message->Header.TxId);
}

/* 写 SRB 入口：只做准入和入队，切片投递交给排水。 */
NTSTATUS
DiskQueueWriteSrb(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UCHAR TargetId,
    _In_ UINT64 Lba,
    _In_ ULONG BlockCount,
    _In_ ULONG DataLength
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    PYUME_WRITE_REQUEST request;
    KIRQL oldIrql;


    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets || !DiskIsUsableTargetId(TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    disk = &extension->Disk[TargetId];
    /* 弹出等待或 reset 暂停期间不再接收批量写：返回 STATUS_CANCELLED，
       由 SCSI 入口映射成 ABORTED COMMAND。入口这次读只是快速拒绝，锁内
       还会再查一次；reset 的暂停从取水位之前开始，覆盖所有写入口，因此
       暂停之后不会再有 EventId > 水位的写进入 PendingWrites。 */
    if (DiskIsEjectPending(disk) || disk->DirectWritePause != 0) {
        return STATUS_CANCELLED;
    }
    if (DiskIsRemoving(disk) || !DiskIsPresent(disk) || !disk->Configured) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    request = DiskAllocWriteRequest(
        Srb,
        Lba,
        BlockCount,
        DataLength,
        disk->SectorSize);
    if (request == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    /* 弹出等待和 reset 暂停都在写队列锁内复查：入口检查通过后、真正入队
       前，reset 可能已经暂停并取过水位；这次写不能拿着更大的 EventId 溜进
       PendingWrites，否则它被 reset 摘除后仍可能在锁外复制，等待按水位过滤
       会漏掉它。生命周期状态变化的拒绝仍按设备不存在处理。 */
    if (DiskIsEjectPending(disk) || disk->DirectWritePause != 0) {
        KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
        DiskFree(request);
        return STATUS_CANCELLED;
    }
    if (DiskIsRemoving(disk) || !DiskIsPresent(disk) || !disk->Configured) {
        KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
        DiskFree(request);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    /* 取号和入队必须同处这一个临界区：flush/弹出在 WriteQueueLock 下取
       NextEventId 水位，再在下一轮扫描 PendingWrites。若先取号、后入队，
       水位可能已经包含这笔写而扫描还看不到它，SYNCHRONIZE CACHE 会提前
       判定排空。直写路径（DiskMediaTryServe）也遵循同一规则。 */
    request->EventId = DiskNextEventId(extension);
    /* 实例号在写队列锁内取快照：DIRECT ACK 屏障按 EventId 水位加实例号
       过滤，target 复用后旧请求仍带着入队时的实例号。 */
    request->Instance = DiskSnapshotInstance(disk);
    InterlockedExchange(&request->Queued, TRUE);
    InsertTailList(&disk->Queue.PendingWrites, &request->Link);
    disk->Queue.PendingWriteCount++;
    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);

    DiskDrainWriteSlots(DeviceExtension, TargetId);
    return STATUS_PENDING;
}
