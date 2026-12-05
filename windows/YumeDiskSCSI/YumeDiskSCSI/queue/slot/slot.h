#pragma once

#include "..\..\core\protocol.h"

/* 一批写槽里单个槽的地址和容量，供 DiskWriteWriteSlotPayload 写入头部和
   payload 使用。槽本身归应用的输出缓冲所有，驱动不持有它的生命周期。 */
typedef struct _YUME_POSTED_SLOT {
    UINT64 KernelVa;
    ULONG Capacity;
    ULONG TargetId;
} YUME_POSTED_SLOT, *PYUME_POSTED_SLOT;

VOID
DiskResetWriteSlotShapeLocked(
    _Inout_ PYUME_DISK_QUEUE_STATE Queue
);

ULONG
DiskComputeWritePayloadBytes(
    _In_ ULONG SectorSize,
    _In_ ULONG SlotCapacity
);

/* 往应用读批的输出缓冲里写一格事件。直连端点上这块缓冲是提交进程的用户
   地址，映射可能失效：异常在函数内转成 FALSE，调用方按缓冲错误收口。
   调用者持有 ReadQueueLock（批在锁内摘出/放回，事件字节必须在批重新可见
   之前落地）。 */
BOOLEAN
DiskWriteReadSlotEvent(
    _Out_ PYUMEDISK_READ_SLOT_EVENT EventRecord,
    _In_ UINT32 TargetId,
    _In_ UINT64 EventId,
    _In_ UINT64 Lba,
    _In_ ULONG BlockCount,
    _In_ ULONG DataLength
);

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
);

/* Both funnels below call the direct completion callback when the slot came in
   through the control endpoint, so they must not run under a spin lock. */
VOID
DiskCompleteSlot(
    _In_ PVOID DeviceExtension,
    _In_ const YUME_SLOT_OWNER* Owner,
    _In_ NTSTATUS Status
);

VOID
DiskCompleteEventSlot(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId,
    _In_ const YUME_DISK_EVENT_SLOT_STATE* Pending,
    _In_ NTSTATUS Status,
    _In_opt_ const YUMEDISK_DISK_EVENT* EventRecord
);
