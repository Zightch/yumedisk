#include "slot.h"

#include "..\..\core\memory.h"

static
PSRB_IO_CONTROL
DiskGetIoctlControl(
    _In_ PSTORAGE_REQUEST_BLOCK Srb
)
{
    return (PSRB_IO_CONTROL)Srb->DataBuffer;
}

static
PYUMEDISK_MESSAGE
DiskGetIoctlMessage(
    _In_ PSTORAGE_REQUEST_BLOCK Srb
)
{
    return (PYUMEDISK_MESSAGE)(DiskGetIoctlControl(Srb) + 1);
}

/* 已投递批里还没被占用的槽数。改为从链表实时求和，删掉手抄计数器：
   批入链/离链就是计数本身，任何路径都不可能漏减或重复减。
   调用者必须持有 Disk->Queue.WriteQueueLock（遍历 PostedWriteBatches，
   且与 DiskResetWriteSlotShapeLocked 的全部现有调用点一致）。 */
static
ULONG
DiskCountPostedWriteSlotsLocked(
    _In_ PYUME_DISK_QUEUE_STATE Queue
)
{
    PLIST_ENTRY entry;
    ULONG count;

    count = 0;
    for (entry = Queue->PostedWriteBatches.Flink;
         entry != &Queue->PostedWriteBatches;
         entry = entry->Flink) {
        PYUME_WRITE_BATCH batch;

        batch = CONTAINING_RECORD(entry, YUME_WRITE_BATCH, Link);
        if (batch->SlotCount > batch->NextSlot) {
            count += batch->SlotCount - batch->NextSlot;
        }
    }

    return count;
}

/* 调用者必须持有 Disk->Queue.WriteQueueLock：本函数遍历 PostedWriteBatches
   并读取 PendingWriteCount。 */
VOID
DiskResetWriteSlotShapeLocked(
    _Inout_ PYUME_DISK_QUEUE_STATE Queue
)
{
    if (Queue->PendingWriteCount == 0 &&
        DiskCountPostedWriteSlotsLocked(Queue) == 0) {
        Queue->WriteSlotPayloadBytes = 0;
    }
}

ULONG
DiskComputeWritePayloadBytes(
    _In_ ULONG SectorSize,
    _In_ ULONG SlotCapacity
)
{
    ULONG payloadBytes;

    if (SectorSize == 0 || SlotCapacity <= (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE) {
        return 0;
    }

    payloadBytes = SlotCapacity - YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE;
    payloadBytes -= (payloadBytes % SectorSize);
    return payloadBytes;
}

/* 事件记录写进应用读批的输出缓冲。直连端点上那是提交进程的用户地址，
   失效时由 __try 转成 FALSE 上报，不让缺页把内核打蓝屏。 */
BOOLEAN
DiskWriteReadSlotEvent(
    _Out_ PYUMEDISK_READ_SLOT_EVENT EventRecord,
    _In_ UINT32 TargetId,
    _In_ UINT64 EventId,
    _In_ UINT64 Lba,
    _In_ ULONG BlockCount,
    _In_ ULONG DataLength
)
{
    __try {
        EventRecord->EventId = EventId;
        EventRecord->TargetId = TargetId;
        EventRecord->Reserved0 = 0;
        EventRecord->Lba = Lba;
        EventRecord->BlockCount = BlockCount;
        EventRecord->DataLength = DataLength;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return FALSE;
    }

    return TRUE;
}

NTSTATUS
DiskWriteWriteSlotPayload(
    _In_reads_bytes_(TotalBytes) const VOID* SourceBuffer,
    _In_ UINT64 EventId,
    _In_ UINT64 BaseLba,
    _In_ ULONG TotalBytes,
    _In_ ULONG PayloadBytes,
    _In_ ULONG TotalSeq,
    _In_ ULONG Seq,
    _In_ ULONG SectorSize,
    _In_ PYUME_POSTED_SLOT Slot
)
{
    PYUMEDISK_WRITE_SLOT_HEADER header;
    ULONG byteOffset;
    ULONG remainingBytes;
    ULONG fragmentBytes;

    if (Slot->KernelVa == 0 || PayloadBytes == 0 || TotalSeq == 0 || SectorSize == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    byteOffset = Seq * PayloadBytes;
    remainingBytes = TotalBytes - byteOffset;
    fragmentBytes = (remainingBytes < PayloadBytes) ? remainingBytes : PayloadBytes;
    if (Slot->Capacity < YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + fragmentBytes) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    header = (PYUMEDISK_WRITE_SLOT_HEADER)(ULONG_PTR)Slot->KernelVa;
    /* 槽缓冲在直连端点上就是提交进程的用户地址，任何一次写入都可能因为
       映射失效而抛异常。顺序固定为「先清槽头 → 再拷数据 → 最后写字段」：
       中途失效时槽头仍是 0，应用按 EventId == 0 跳过这一格，不会看到
       “头有效、数据残缺”的槽。异常在这里转成状态，调用方按确定错误完成
       那条写出请求（见 fill.c）。 */
    __try {
        RtlZeroMemory(header, (SIZE_T)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE);
        RtlCopyMemory(
            header->Data,
            (const PUCHAR)SourceBuffer + byteOffset,
            fragmentBytes);
        header->EventId = EventId;
        header->Seq = Seq;
        header->TotalSeq = TotalSeq;
        header->TargetId = Slot->TargetId;
        header->Reserved0 = 0;
        header->Lba = BaseLba + (byteOffset / SectorSize);
        header->ByteOffsetInWrite = byteOffset;
        header->DataLength = fragmentBytes;
        header->Flags = 0;
        header->Reserved1 = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_USER_BUFFER;
    }

    return STATUS_SUCCESS;
}

/* Report a finished slot to whoever owns it. The direct endpoint path calls back
   into YumeDiskKMDF, which runs at DISPATCH_LEVEL or below and must therefore not
   be reached while holding a spin lock. */
static
VOID
DiskNotifyDirectSlot(
    _In_ const YUME_SLOT_OWNER* Owner,
    _In_ NTSTATUS Status
)
{
    PYUMEDISK_CONTROL_COMPLETE_ROUTINE complete;

    if (Owner->CompletionRoutine == 0ull) {
        return;
    }

    complete = (PYUMEDISK_CONTROL_COMPLETE_ROUTINE)(ULONG_PTR)Owner->CompletionRoutine;
    complete(Owner->CompletionContext, Owner->Token, Status);
}

VOID
DiskCompleteSlot(
    _In_ PVOID DeviceExtension,
    _In_ const YUME_SLOT_OWNER* Owner,
    _In_ NTSTATUS Status
)
{
    PSRB_IO_CONTROL srbIoControl;
    PYUMEDISK_MESSAGE message;

    if (Owner->Srb == NULL) {
        DiskNotifyDirectSlot(Owner, Status);
        return;
    }

    srbIoControl = DiskGetIoctlControl(Owner->Srb);
    message = DiskGetIoctlMessage(Owner->Srb);
    DiskInitMessageStatus(message, Owner->Command, Status, 0);
    DiskCompleteIoctlSrb(Owner->Srb, srbIoControl, Status, message->Header.Size);
    StorPortNotification(RequestComplete, DeviceExtension, Owner->Srb);
}

VOID
DiskCompleteEventSlot(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId,
    _In_ const YUME_DISK_EVENT_SLOT_STATE* Pending,
    _In_ NTSTATUS Status,
    _In_opt_ const YUMEDISK_DISK_EVENT* EventRecord
)
{
    YUME_SLOT_OWNER owner;
    PSRB_IO_CONTROL srbIoControl;
    PYUMEDISK_MESSAGE message;

    if (NT_SUCCESS(Status)) {
        if (Pending->KernelVa == 0ull ||
            Pending->Capacity < sizeof(YUMEDISK_DISK_EVENT) ||
            EventRecord == NULL) {
            Status = STATUS_DEVICE_PROTOCOL_ERROR;
        } else {
            RtlCopyMemory(
                (PVOID)(ULONG_PTR)Pending->KernelVa,
                EventRecord,
                sizeof(YUMEDISK_DISK_EVENT));
        }
    }

    if (Pending->PendingSrb == NULL) {
        owner.Srb = NULL;
        owner.Token = Pending->PendingToken;
        owner.CompletionContext = Pending->PendingCompletionContext;
        owner.CompletionRoutine = Pending->PendingCompletionRoutine;
        owner.Command = YumeDiskCommandSubmitEventSlot;
        DiskNotifyDirectSlot(&owner, Status);
        return;
    }

    srbIoControl = DiskGetIoctlControl(Pending->PendingSrb);
    message = DiskGetIoctlMessage(Pending->PendingSrb);
    DiskInitMessageStatus(message, YumeDiskCommandSubmitEventSlot, Status, 0);
    message->Header.TargetId = TargetId;
    DiskCompleteIoctlSrb(Pending->PendingSrb, srbIoControl, Status, message->Header.Size);
    StorPortNotification(RequestComplete, DeviceExtension, Pending->PendingSrb);
}
