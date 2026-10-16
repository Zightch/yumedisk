#include "queue.h"
#include "internal.h"
#include "read/read.h"
#include "slot/slot.h"
#include "write/write.h"

#include "..\\core\\memory.h"

/* Validate a read slot descriptor and queue it again. The plain re-post command
   and the merged ack + re-post command share this path; they differ only in
   which SRB owns the slot, and the merged command settles the previous read of
   that slot before getting here. */
NTSTATUS
DiskRegisterReadSlot(
    _In_ PVOID DeviceExtension,
    _In_ const YUME_SLOT_OWNER* Owner,
    _In_ const YUMEDISK_SLOT_DESCRIPTOR* SlotDescriptor,
    _In_ UINT64 SessionId,
    _In_ UINT32 HeaderTargetId
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    PYUME_POSTED_SLOT postedSlot;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (SlotDescriptor->SessionId != SessionId ||
        SlotDescriptor->TargetId != HeaderTargetId ||
        SlotDescriptor->SlotType != YumeDiskSlotTypeRead ||
        SlotDescriptor->KernelVa == 0 ||
        SlotDescriptor->TargetId >= extension->MaxTargets ||
        !DiskIsUsableTargetId(SlotDescriptor->TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    if (SlotDescriptor->Capacity < sizeof(YUMEDISK_READ_SLOT_EVENT)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    disk = &extension->Disk[SlotDescriptor->TargetId];
    if (!disk->Present || !disk->Configured) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    postedSlot = DiskAllocPostedSlot(Owner, SlotDescriptor);
    if (postedSlot == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    KeAcquireSpinLock(&disk->Queue.ReadQueueLock, &oldIrql);
    InsertTailList(&disk->Queue.PostedReadSlots, &postedSlot->Link);
    disk->Queue.PostedReadSlotCount++;
    KeReleaseSpinLock(&disk->Queue.ReadQueueLock, oldIrql);

    DiskTickProgress(extension);
    DiskDrainReadSlots(DeviceExtension, (UCHAR)SlotDescriptor->TargetId);
    return STATUS_PENDING;
}

/* Merged ack + re-post: settle the previous read of this slot through this
   request, then queue the slot again. A failed settlement (no such request, or
   a mismatched length) is not a command failure: drop the ack and queue the
   slot anyway, so the app never spins on retrying the same ack. */
NTSTATUS
DiskHandleReadAckSlotIoctl(
    _In_ PVOID DeviceExtension,
    _In_ const YUME_SLOT_OWNER* Owner,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PYUMEDISK_READ_ACK_SLOT readAckSlot;
    NTSTATUS status;

    if (Message->Header.PayloadLength < sizeof(*readAckSlot)) {
        return STATUS_INVALID_PARAMETER;
    }

    readAckSlot = (PYUMEDISK_READ_ACK_SLOT)Message->Payload;

    if (readAckSlot->EventId != 0) {
        (VOID)DiskApplyReadAck(
            DeviceExtension,
            Message->Header.TargetId,
            readAckSlot->EventId,
            readAckSlot->IoStatus,
            readAckSlot->DataLength,
            readAckSlot->PayloadVa);
    }

    status = DiskRegisterReadSlot(
        DeviceExtension,
        Owner,
        &readAckSlot->Slot,
        Message->Header.SessionId,
        Message->Header.TargetId);

    return status;
}

NTSTATUS
DiskHandleSubmitSlotIoctl(
    _In_ PVOID DeviceExtension,
    _In_ const YUME_SLOT_OWNER* Owner,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PDEVICE_CONTEXT extension;
    PYUMEDISK_SUBMIT_SLOT submitSlot;
    YUMEDISK_SLOT_DESCRIPTOR* slotDescriptor;
    PYUME_DISK disk;
    PYUME_POSTED_SLOT postedSlot;
    KIRQL oldIrql;
    ULONG writePayloadBytes;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (Message->Header.PayloadLength < sizeof(*submitSlot)) {
        return STATUS_INVALID_PARAMETER;
    }

    submitSlot = (PYUMEDISK_SUBMIT_SLOT)Message->Payload;
    slotDescriptor = &submitSlot->Slot;
    if (slotDescriptor->SessionId != Message->Header.SessionId ||
        slotDescriptor->TargetId != Message->Header.TargetId ||
        slotDescriptor->KernelVa == 0 ||
        slotDescriptor->TargetId >= extension->MaxTargets ||
        !DiskIsUsableTargetId(slotDescriptor->TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    disk = &extension->Disk[slotDescriptor->TargetId];
    if (!disk->Present || !disk->Configured) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    if (slotDescriptor->SlotType == YumeDiskSlotTypeRead) {
        return DiskRegisterReadSlot(
            DeviceExtension,
            Owner,
            slotDescriptor,
            Message->Header.SessionId,
            Message->Header.TargetId);
    }

    if (slotDescriptor->SlotType == YumeDiskSlotTypeWrite) {
        writePayloadBytes = DiskComputeWritePayloadBytes(disk->SectorSize, slotDescriptor->Capacity);
        if (writePayloadBytes == 0) {
            return STATUS_BUFFER_TOO_SMALL;
        }
    } else {
        return STATUS_INVALID_PARAMETER;
    }

    postedSlot = DiskAllocPostedSlot(Owner, slotDescriptor);
    if (postedSlot == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    writePayloadBytes = DiskComputeWritePayloadBytes(disk->SectorSize, slotDescriptor->Capacity);
    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    if (disk->Queue.WriteSlotPayloadBytes == 0) {
        disk->Queue.WriteSlotPayloadBytes = writePayloadBytes;
    } else if (disk->Queue.WriteSlotPayloadBytes != writePayloadBytes) {
        KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
        DiskFree(postedSlot);
        return STATUS_INVALID_PARAMETER;
    }

    InsertTailList(&disk->Queue.PostedWriteSlots, &postedSlot->Link);
    disk->Queue.PostedWriteSlotCount++;
    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);

    DiskTickProgress(extension);
    DiskDrainWriteSlots(DeviceExtension, (UCHAR)slotDescriptor->TargetId);
    return STATUS_PENDING;
}

NTSTATUS
DiskHandleCancelSlotIoctl(
    _In_ PVOID DeviceExtension,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PDEVICE_CONTEXT extension;
    PYUMEDISK_CANCEL_SLOT cancelSlot;
    PYUME_DISK disk;
    PYUME_POSTED_SLOT removedSlot;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (Message->Header.PayloadLength < sizeof(*cancelSlot)) {
        return STATUS_INVALID_PARAMETER;
    }

    cancelSlot = (PYUMEDISK_CANCEL_SLOT)Message->Payload;
    if (cancelSlot->TargetId != Message->Header.TargetId ||
        cancelSlot->TargetId >= extension->MaxTargets ||
        !DiskIsUsableTargetId(cancelSlot->TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    disk = &extension->Disk[cancelSlot->TargetId];
    removedSlot = NULL;

    if (cancelSlot->SlotType == YumeDiskSlotTypeRead) {
        KeAcquireSpinLock(&disk->Queue.ReadQueueLock, &oldIrql);
        removedSlot = DiskRemovePostedSlotByIdLocked(
            &disk->Queue.PostedReadSlots,
            cancelSlot->SlotId);
        if (removedSlot != NULL) {
            disk->Queue.PostedReadSlotCount--;
        }
        KeReleaseSpinLock(&disk->Queue.ReadQueueLock, oldIrql);
    } else if (cancelSlot->SlotType == YumeDiskSlotTypeWrite) {
        KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
        removedSlot = DiskRemovePostedSlotByIdLocked(
            &disk->Queue.PostedWriteSlots,
            cancelSlot->SlotId);
        if (removedSlot != NULL) {
            disk->Queue.PostedWriteSlotCount--;
            DiskResetWriteSlotShapeLocked(&disk->Queue);
        }
        KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
    } else {
        return STATUS_INVALID_PARAMETER;
    }

    if (removedSlot == NULL) {
        return STATUS_NOT_FOUND;
    }

    DiskCompleteSlot(DeviceExtension, removedSlot, STATUS_CANCELLED);
    DiskFree(removedSlot);
    DiskInitMessageStatus(Message, YumeDiskCommandCancelSlot, STATUS_SUCCESS, 0);
    return STATUS_SUCCESS;
}
