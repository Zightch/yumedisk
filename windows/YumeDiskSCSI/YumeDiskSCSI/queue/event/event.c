#include "event.h"

#include "..\\slot\\slot.h"

VOID
DiskCompletePendingEventSlot(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ NTSTATUS Status,
    _In_opt_ const YUMEDISK_DISK_EVENT* EventRecord
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    YUME_DISK_EVENT_SLOT_STATE pending;
    BOOLEAN claimed;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets) {
        return;
    }

    disk = &extension->Disk[TargetId];
    RtlZeroMemory(&pending, sizeof(pending));
    claimed = FALSE;

    KeAcquireSpinLock(&disk->EventSlot.Lock, &oldIrql);
    if (disk->EventSlot.PendingSrb != NULL ||
        disk->EventSlot.PendingCompletionRoutine != 0ull) {
        pending = disk->EventSlot;
        disk->EventSlot.PendingSrb = NULL;
        disk->EventSlot.PendingToken = 0ull;
        disk->EventSlot.PendingCompletionContext = 0ull;
        disk->EventSlot.PendingCompletionRoutine = 0ull;
        disk->EventSlot.SlotId = 0ull;
        disk->EventSlot.KernelVa = 0ull;
        disk->EventSlot.Capacity = 0u;
        disk->EventSlot.Flags = 0u;
        claimed = TRUE;
    }
    KeReleaseSpinLock(&disk->EventSlot.Lock, oldIrql);

    if (!claimed) {
        return;
    }

    DiskCompleteEventSlot(
        DeviceExtension,
        (UCHAR)TargetId,
        &pending,
        Status,
        EventRecord);
}

NTSTATUS
DiskHandleSubmitEventSlotIoctl(
    _In_ PVOID DeviceExtension,
    _In_ const YUME_SLOT_OWNER* Owner,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PDEVICE_CONTEXT extension;
    PYUMEDISK_SUBMIT_EVENT_SLOT submitEventSlot;
    YUMEDISK_EVENT_SLOT_DESCRIPTOR* slotDescriptor;
    PYUME_DISK disk;
    KIRQL oldIrql;
    NTSTATUS status;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (Message->Header.PayloadLength < sizeof(*submitEventSlot)) {
        return STATUS_INVALID_PARAMETER;
    }

    submitEventSlot = (PYUMEDISK_SUBMIT_EVENT_SLOT)Message->Payload;
    slotDescriptor = &submitEventSlot->Slot;
    if (slotDescriptor->SessionId != Message->Header.SessionId ||
        slotDescriptor->TargetId != Message->Header.TargetId ||
        slotDescriptor->TargetId >= extension->MaxTargets ||
        !DiskIsUsableTargetId(slotDescriptor->TargetId) ||
        slotDescriptor->SlotId == 0ull ||
        slotDescriptor->KernelVa == 0ull ||
        slotDescriptor->Capacity < sizeof(YUMEDISK_DISK_EVENT)) {
        return STATUS_INVALID_PARAMETER;
    }

    disk = &extension->Disk[slotDescriptor->TargetId];
    if (!disk->Present || !disk->Configured) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    status = STATUS_PENDING;
    KeAcquireSpinLock(&disk->EventSlot.Lock, &oldIrql);
    if (disk->EventSlot.PendingSrb != NULL ||
        disk->EventSlot.PendingCompletionRoutine != 0ull) {
        status = STATUS_DEVICE_BUSY;
    } else {
        disk->EventSlot.PendingSrb = Owner->Srb;
        disk->EventSlot.PendingToken = Owner->Token;
        disk->EventSlot.PendingCompletionContext = Owner->CompletionContext;
        disk->EventSlot.PendingCompletionRoutine = Owner->CompletionRoutine;
        disk->EventSlot.SlotId = slotDescriptor->SlotId;
        disk->EventSlot.KernelVa = slotDescriptor->KernelVa;
        disk->EventSlot.Capacity = slotDescriptor->Capacity;
        disk->EventSlot.Flags = slotDescriptor->Flags;
    }
    KeReleaseSpinLock(&disk->EventSlot.Lock, oldIrql);

    return status;
}
