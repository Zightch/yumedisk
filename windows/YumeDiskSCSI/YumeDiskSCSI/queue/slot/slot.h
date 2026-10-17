#pragma once

#include "..\..\core\protocol.h"

typedef struct _YUME_POSTED_SLOT {
    LIST_ENTRY Link;
    YUME_SLOT_OWNER Owner;
    UINT64 SlotId;
    UINT64 KernelVa;
    ULONG Capacity;
    ULONG TargetId;
    ULONG SlotType;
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

PYUME_POSTED_SLOT
DiskAllocPostedSlot(
    _In_ const YUME_SLOT_OWNER* Owner,
    _In_ const YUMEDISK_SLOT_DESCRIPTOR* Slot
);

PYUME_POSTED_SLOT
DiskRemovePostedSlotByIdLocked(
    _Inout_ PLIST_ENTRY SlotList,
    _In_ UINT64 SlotId
);

VOID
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
