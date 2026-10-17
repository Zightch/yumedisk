#include "read.h"

#include "..\internal.h"
#include "..\slot\slot.h"
#include "..\..\core\memory.h"

/* Clearing the signature before the object goes away is what makes a stale
   pointer visible to DiskCompleteReadRequest: a request that still looks valid
   when somebody settles it for the second time no longer carries its own
   signature. */
static
VOID
DiskFreeReadRequest(
    _In_ PYUME_READ_REQUEST Request
)
{
    Request->Signature = 0u;
    DiskFree(Request);
}

static
VOID
DiskFreeReadParentRequest(
    _In_ PYUME_READ_PARENT_REQUEST Parent
)
{
    Parent->Signature = 0u;
    DiskFree(Parent);
}

static
PYUME_READ_PARENT_REQUEST
DiskAllocReadParentRequest(
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG TotalDataLength
)
{
    PYUME_READ_PARENT_REQUEST parent;

    parent = (PYUME_READ_PARENT_REQUEST)DiskAlloc(sizeof(*parent));
    if (parent == NULL) {
        return NULL;
    }

    RtlZeroMemory(parent, sizeof(*parent));
    parent->Srb = Srb;
    parent->TotalDataLength = TotalDataLength;
    parent->FinalStatus = STATUS_SUCCESS;
    parent->Signature = YUME_READ_PARENT_SIGNATURE;
    return parent;
}

static
PYUME_READ_REQUEST
DiskAllocReadRequest(
    _In_ PYUME_READ_PARENT_REQUEST Parent,
    _In_ UINT64 EventId,
    _In_ UINT64 Lba,
    _In_ ULONG BlockCount,
    _In_ ULONG DataLength,
    _In_ ULONG ByteOffset
)
{
    PYUME_READ_REQUEST request;

    request = (PYUME_READ_REQUEST)DiskAlloc(sizeof(*request));
    if (request == NULL) {
        return NULL;
    }

    RtlZeroMemory(request, sizeof(*request));
    request->Parent = Parent;
    request->EventId = EventId;
    request->Lba = Lba;
    request->BlockCount = BlockCount;
    request->DataLength = DataLength;
    request->ByteOffset = ByteOffset;
    request->Signature = YUME_READ_REQUEST_SIGNATURE;
    return request;
}

static
PYUME_READ_REQUEST
DiskFindNextPendingReadLocked(
    _In_ const PYUME_DISK_QUEUE_STATE Queue
)
{
    PLIST_ENTRY entry;

    for (entry = Queue->PendingReads.Flink;
         entry != &Queue->PendingReads;
         entry = entry->Flink) {
        PYUME_READ_REQUEST request;

        request = CONTAINING_RECORD(entry, YUME_READ_REQUEST, Link);
        if (!request->SlotIssued) {
            return request;
        }
    }

    return NULL;
}

static
NTSTATUS
DiskQueryReadParentFinalStatus(
    _In_ PYUME_READ_PARENT_REQUEST Parent
)
{
    return (NTSTATUS)InterlockedCompareExchange(&Parent->FinalStatus, STATUS_SUCCESS, STATUS_SUCCESS);
}

static
VOID
DiskDetachPendingReadSiblingsLocked(
    _Inout_ PYUME_DISK_QUEUE_STATE Queue,
    _In_ PYUME_READ_PARENT_REQUEST Parent,
    _Inout_ PLIST_ENTRY DetachedRequests
)
{
    PLIST_ENTRY entry;

    entry = Queue->PendingReads.Flink;
    while (entry != &Queue->PendingReads) {
        PLIST_ENTRY nextEntry;
        PYUME_READ_REQUEST request;

        nextEntry = entry->Flink;
        request = CONTAINING_RECORD(entry, YUME_READ_REQUEST, Link);
        if (request->Parent == Parent && !request->SlotIssued) {
            RemoveEntryList(&request->Link);
            Queue->PendingReadCount--;
            InsertTailList(DetachedRequests, &request->Link);
        }

        entry = nextEntry;
    }
}

static
PYUME_READ_REQUEST
DiskFindReadRequestByEventIdLocked(
    _In_ const PYUME_DISK_QUEUE_STATE Queue,
    _In_ UINT64 EventId
)
{
    PLIST_ENTRY entry;

    for (entry = Queue->PendingReads.Flink;
         entry != &Queue->PendingReads;
         entry = entry->Flink) {
        PYUME_READ_REQUEST request;

        request = CONTAINING_RECORD(entry, YUME_READ_REQUEST, Link);
        if (request->EventId == EventId) {
            return request;
        }
    }

    return NULL;
}

/* Settle one read fragment. Every path that finishes a fragment funnels
   through here, so this is where a fragment is allowed to be settled at most
   once: settling twice would decrement OutstandingFragmentCount twice and
   complete the same SRB twice, which reaches Storport as a controller error
   (disk Event 11, RaidUnitCompleteRequest bugcheck). An object that no longer
   carries its own signature has already been settled and freed, one whose
   Completed flag is already set is being settled for the second time. Both are
   counted and dropped instead of being passed on, so the path stays visible
   without taking the machine down. */
VOID
DiskCompleteReadRequest(
    _In_ PVOID DeviceExtension,
    _In_ PYUME_READ_REQUEST Request,
    _In_ NTSTATUS Status
)
{
    PDEVICE_CONTEXT extension;
    PYUME_READ_PARENT_REQUEST parent;
    LONG remainingFragments;
    NTSTATUS finalStatus;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    parent = Request->Parent;

    if (Request->Signature != YUME_READ_REQUEST_SIGNATURE ||
        parent == NULL ||
        parent->Signature != YUME_READ_PARENT_SIGNATURE) {
        InterlockedIncrement64(&extension->DebugReadCompletionsRejected);
        return;
    }

    if (InterlockedExchange(&Request->Completed, TRUE) != FALSE) {
        InterlockedIncrement64(&extension->DebugReadDuplicated);
        return;
    }

    if (!NT_SUCCESS(Status)) {
        (VOID)InterlockedCompareExchange(&parent->FinalStatus, Status, STATUS_SUCCESS);
    }

    remainingFragments = InterlockedDecrement(&parent->OutstandingFragmentCount);
    if (remainingFragments == 0) {
        if (parent->Signature != YUME_READ_PARENT_SIGNATURE) {
            InterlockedIncrement64(&extension->DebugReadCompletionsRejected);
            DiskFreeReadRequest(Request);
            return;
        }

        if (InterlockedExchange(&parent->Completed, TRUE) != FALSE) {
            InterlockedIncrement64(&extension->DebugReadDuplicated);
            DiskFreeReadRequest(Request);
            return;
        }

        finalStatus = DiskQueryReadParentFinalStatus(parent);
        if (NT_SUCCESS(finalStatus)) {
            InterlockedIncrement64(&extension->DebugReadRequestsCompleted);
            DiskCompleteScsiSrb(
                DeviceExtension,
                parent->Srb,
                STATUS_SUCCESS,
                parent->TotalDataLength);
        } else {
            InterlockedIncrement64(&extension->DebugReadRequestsFailed);
            DiskCompleteScsiSrb(DeviceExtension, parent->Srb, finalStatus, 0);
        }

        DiskTickProgress(extension);
        DiskFreeReadParentRequest(parent);
    }

    DiskFreeReadRequest(Request);
}

VOID
DiskDrainReadSlots(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    disk = &extension->Disk[TargetId];

    for (;;) {
        KIRQL oldIrql;
        PYUME_DISK_QUEUE_STATE queue;
        PYUME_READ_REQUEST request;
        PYUME_POSTED_SLOT slot;

        queue = &disk->Queue;
        KeAcquireSpinLock(&queue->ReadQueueLock, &oldIrql);
        request = DiskFindNextPendingReadLocked(queue);
        if (request == NULL || IsListEmpty(&queue->PostedReadSlots)) {
            KeReleaseSpinLock(&queue->ReadQueueLock, oldIrql);
            break;
        }

        slot = CONTAINING_RECORD(RemoveHeadList(&queue->PostedReadSlots), YUME_POSTED_SLOT, Link);
        queue->PostedReadSlotCount--;
        request->SlotIssued = TRUE;
        queue->PendingReadIssuedCount++;
        KeReleaseSpinLock(&queue->ReadQueueLock, oldIrql);

        if (NT_SUCCESS(DiskWriteReadSlotEvent(
                request->EventId,
                request->Lba,
                request->BlockCount,
                request->DataLength,
                slot))) {
            InterlockedIncrement64(&extension->DebugReadSlotsIssued);
            DiskTickProgress(extension);
            DiskCompleteSlot(DeviceExtension, slot, STATUS_SUCCESS);
        } else {
            DiskCompleteSlot(DeviceExtension, slot, STATUS_BUFFER_TOO_SMALL);
        }

        DiskFree(slot);
    }
}

NTSTATUS
DiskQueueReadSrb(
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
    PYUME_READ_PARENT_REQUEST parent;
    LIST_ENTRY stagedRequests;
    PYUME_READ_REQUEST request;
    ULONG splitBytes;
    ULONG fragmentCount;
    ULONG fragmentIndex;
    ULONG blockOffset;
    ULONG byteOffset;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets || !DiskIsUsableTargetId(TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    disk = &extension->Disk[TargetId];
    if (!disk->Present || !disk->Configured) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    parent = DiskAllocReadParentRequest(Srb, DataLength);
    if (parent == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    splitBytes = disk->ReadSplitBytes;
    if (DataLength == 0u) {
        fragmentCount = 1u;
        splitBytes = 0u;
    } else {
        if (splitBytes == 0u || splitBytes > DataLength) {
            splitBytes = DataLength;
        }

        fragmentCount = (ULONG)((((UINT64)DataLength) + splitBytes - 1u) / splitBytes);
    }

    InitializeListHead(&stagedRequests);
    blockOffset = 0u;
    byteOffset = 0u;
    for (fragmentIndex = 0; fragmentIndex < fragmentCount; ++fragmentIndex) {
        UINT64 fragmentLba;
        ULONG fragmentBytes;
        ULONG fragmentBlockCount;

        if (DataLength == 0u) {
            fragmentLba = Lba;
            fragmentBytes = 0u;
            fragmentBlockCount = 0u;
        } else {
            ULONG remainingBytes;

            remainingBytes = DataLength - byteOffset;
            fragmentBytes = (remainingBytes < splitBytes) ? remainingBytes : splitBytes;
            fragmentBlockCount = fragmentBytes / disk->SectorSize;
            fragmentLba = Lba + blockOffset;
        }

        request = DiskAllocReadRequest(
            parent,
            DiskNextEventId(extension),
            fragmentLba,
            fragmentBlockCount,
            fragmentBytes,
            byteOffset);
        if (request == NULL) {
            while (!IsListEmpty(&stagedRequests)) {
                request = CONTAINING_RECORD(RemoveHeadList(&stagedRequests), YUME_READ_REQUEST, Link);
                DiskFreeReadRequest(request);
            }

            DiskFreeReadParentRequest(parent);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        InsertTailList(&stagedRequests, &request->Link);
        blockOffset += fragmentBlockCount;
        byteOffset += fragmentBytes;
    }

    if (blockOffset != BlockCount) {
        while (!IsListEmpty(&stagedRequests)) {
            request = CONTAINING_RECORD(RemoveHeadList(&stagedRequests), YUME_READ_REQUEST, Link);
            DiskFreeReadRequest(request);
        }

        DiskFreeReadParentRequest(parent);
        return STATUS_INVALID_PARAMETER;
    }

    parent->OutstandingFragmentCount = (LONG)fragmentCount;

    KeAcquireSpinLock(&disk->Queue.ReadQueueLock, &oldIrql);
    while (!IsListEmpty(&stagedRequests)) {
        request = CONTAINING_RECORD(RemoveHeadList(&stagedRequests), YUME_READ_REQUEST, Link);
        InsertTailList(&disk->Queue.PendingReads, &request->Link);
    }
    disk->Queue.PendingReadCount += fragmentCount;
    KeReleaseSpinLock(&disk->Queue.ReadQueueLock, oldIrql);

    InterlockedIncrement64(&extension->DebugReadRequestsQueued);
    DiskTickProgress(extension);
    DiskDrainReadSlots(DeviceExtension, TargetId);
    return STATUS_PENDING;
}

/* Settle one issued read: copy the payload into the owning SRB and finish the
   read with the ack status, taking down the sibling fragments of the same
   parent request when the ack reports an error. Returns STATUS_NOT_FOUND when
   no request matches the ack. */
NTSTATUS
DiskApplyReadAck(
    _In_ PVOID DeviceExtension,
    _In_ UINT32 TargetId,
    _In_ UINT64 EventId,
    _In_ NTSTATUS IoStatus,
    _In_ ULONG DataLength,
    _In_ UINT64 KernelVa
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    PYUME_READ_REQUEST request;
    PYUME_READ_PARENT_REQUEST parent;
    LIST_ENTRY detachedRequests;
    KIRQL oldIrql;
    NTSTATUS commandStatus;
    NTSTATUS completionStatus;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets || !DiskIsUsableTargetId(TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    disk = &extension->Disk[TargetId];
    InitializeListHead(&detachedRequests);
    commandStatus = STATUS_SUCCESS;

    KeAcquireSpinLock(&disk->Queue.ReadQueueLock, &oldIrql);
    request = DiskFindReadRequestByEventIdLocked(&disk->Queue, EventId);
    if (request == NULL) {
        KeReleaseSpinLock(&disk->Queue.ReadQueueLock, oldIrql);
        return STATUS_NOT_FOUND;
    }

    parent = request->Parent;
    RemoveEntryList(&request->Link);
    disk->Queue.PendingReadCount--;
    if (request->SlotIssued && disk->Queue.PendingReadIssuedCount != 0) {
        disk->Queue.PendingReadIssuedCount--;
    }

    completionStatus = IoStatus;
    if (NT_SUCCESS(completionStatus)) {
        if (DataLength != request->DataLength) {
            completionStatus = STATUS_INVALID_PARAMETER;
            commandStatus = STATUS_INVALID_PARAMETER;
        } else if (DataLength != 0u && KernelVa == 0ull) {
            completionStatus = STATUS_INVALID_PARAMETER;
            commandStatus = STATUS_INVALID_PARAMETER;
        }
    }

    if (!NT_SUCCESS(completionStatus)) {
        (VOID)InterlockedCompareExchange(&parent->FinalStatus, completionStatus, STATUS_SUCCESS);
        DiskDetachPendingReadSiblingsLocked(&disk->Queue, parent, &detachedRequests);
    }
    KeReleaseSpinLock(&disk->Queue.ReadQueueLock, oldIrql);

    if (NT_SUCCESS(completionStatus)) {
        if (NT_SUCCESS(DiskQueryReadParentFinalStatus(parent)) &&
            DataLength != 0u) {
            RtlCopyMemory(
                (PUCHAR)parent->Srb->DataBuffer + request->ByteOffset,
                (PVOID)(ULONG_PTR)KernelVa,
                DataLength);
        }

        InterlockedIncrement64(&extension->DebugReadAcksApplied);
    }

    DiskCompleteReadRequest(DeviceExtension, request, completionStatus);
    while (!IsListEmpty(&detachedRequests)) {
        PYUME_READ_REQUEST detachedRequest;

        detachedRequest =
            CONTAINING_RECORD(RemoveHeadList(&detachedRequests), YUME_READ_REQUEST, Link);
        DiskCompleteReadRequest(DeviceExtension, detachedRequest, completionStatus);
    }

    return commandStatus;
}

NTSTATUS
DiskHandleReadAckIoctl(
    _In_ PVOID DeviceExtension,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PDEVICE_CONTEXT extension;
    PYUMEDISK_READ_ACK readAck;
    NTSTATUS status;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (Message->Header.PayloadLength < sizeof(*readAck) ||
        Message->Header.TargetId >= extension->MaxTargets ||
        !DiskIsUsableTargetId(Message->Header.TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    readAck = (PYUMEDISK_READ_ACK)Message->Payload;
    status = DiskApplyReadAck(
        DeviceExtension,
        Message->Header.TargetId,
        readAck->EventId,
        readAck->IoStatus,
        readAck->DataLength,
        readAck->KernelVa);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    DiskInitMessageStatus(Message, YumeDiskCommandReadAck, STATUS_SUCCESS, 0);
    return status;
}
