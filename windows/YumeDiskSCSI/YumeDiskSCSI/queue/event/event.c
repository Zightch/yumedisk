#include "event.h"

#include "..\\slot\\slot.h"

/* 取走挂起的 event slot。调用者持有 EventSlot.Lock。 */
static
BOOLEAN
DiskClaimPendingEventSlotLocked(
    _Inout_ PYUME_DISK Disk,
    _Out_ PYUME_DISK_EVENT_SLOT_STATE Pending
)
{
    if (Disk->EventSlot.PendingSrb == NULL &&
        Disk->EventSlot.PendingCompletionRoutine == 0ull) {
        return FALSE;
    }

    *Pending = Disk->EventSlot;
    Disk->EventSlot.PendingSrb = NULL;
    Disk->EventSlot.PendingToken = 0ull;
    Disk->EventSlot.PendingCompletionContext = 0ull;
    Disk->EventSlot.PendingCompletionRoutine = 0ull;
    Disk->EventSlot.SlotId = 0ull;
    Disk->EventSlot.KernelVa = 0ull;
    Disk->EventSlot.Capacity = 0u;
    return TRUE;
}

/* 取走一格 latch。StopPending 先于 TargetRemoved：前者还有 SRB 在等 ack，
   后者只是最终状态通知。调用者持有 EventSlot.Lock。 */
static
BOOLEAN
DiskTakeLatchedEventLocked(
    _Inout_ PYUME_DISK Disk,
    _Out_ ULONG* EventKind,
    _Out_ LONG* EventStatus,
    _Out_ UINT32* EventFlags
)
{
    if (Disk->PendingStopEvent != 0) {
        *EventKind = YumeDiskDiskEventStopPending;
        *EventStatus = Disk->PendingStopEventStatus;
        *EventFlags = (UINT32)Disk->PendingStopEventAttempt;
        Disk->PendingStopEvent = 0;
        Disk->PendingStopEventStatus = 0;
        Disk->PendingStopEventAttempt = 0;
        return TRUE;
    }

    if (Disk->PendingTargetRemoved != 0) {
        *EventKind = YumeDiskDiskEventTargetRemoved;
        *EventStatus = Disk->PendingTargetRemovedStatus;
        *EventFlags = 0u;
        Disk->PendingTargetRemoved = 0;
        return TRUE;
    }

    return FALSE;
}

/* 弹出失败时撤掉还没交付的 StopPending。已经交付给应用的事件不受影响，
   但不能在下一次 SubmitEventSlot 时补发一条过期的接管请求。只撤
   ExpectedInstance 仍然当前的 target。 */
VOID
DiskDiscardStopEvent(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 ExpectedInstance
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    KIRQL instanceIrql;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets) {
        return;
    }

    disk = &extension->Disk[TargetId];
    KeAcquireSpinLock(&disk->InstanceLock, &instanceIrql);
    if (!DiskInstanceIsCurrent(disk, ExpectedInstance)) {
        KeReleaseSpinLock(&disk->InstanceLock, instanceIrql);
        return;
    }

    KeAcquireSpinLock(&disk->EventSlot.Lock, &oldIrql);
    disk->PendingStopEvent = 0;
    disk->PendingStopEventStatus = 0;
    disk->PendingStopEventAttempt = 0;
    KeReleaseSpinLock(&disk->EventSlot.Lock, oldIrql);
    KeReleaseSpinLock(&disk->InstanceLock, instanceIrql);
}

static
VOID
DiskCompleteClaimedEventSlot(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ const YUME_DISK_EVENT_SLOT_STATE* Pending,
    _In_ ULONG EventKind,
    _In_ LONG EventStatus,
    _In_ UINT32 EventFlags
)
{
    YUMEDISK_DISK_EVENT eventRecord;

    RtlZeroMemory(&eventRecord, sizeof(eventRecord));
    eventRecord.EventKind = EventKind;
    eventRecord.Flags = EventFlags;
    eventRecord.Status = EventStatus;
    DiskCompleteEventSlot(
        DeviceExtension,
        (UCHAR)TargetId,
        Pending,
        STATUS_SUCCESS,
        &eventRecord);
}

BOOLEAN
DiskCompletePendingEventSlot(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 ExpectedInstance,
    _In_ NTSTATUS Status,
    _In_opt_ const YUMEDISK_DISK_EVENT* EventRecord
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    YUME_DISK_EVENT_SLOT_STATE pending;
    BOOLEAN claimed;
    KIRQL instanceIrql;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets) {
        return FALSE;
    }

    disk = &extension->Disk[TargetId];
    RtlZeroMemory(&pending, sizeof(pending));
    claimed = FALSE;

    KeAcquireSpinLock(&disk->InstanceLock, &instanceIrql);
    if (!DiskInstanceIsCurrent(disk, ExpectedInstance)) {
        KeReleaseSpinLock(&disk->InstanceLock, instanceIrql);
        return FALSE;
    }

    KeAcquireSpinLock(&disk->EventSlot.Lock, &oldIrql);
    claimed = DiskClaimPendingEventSlotLocked(disk, &pending);
    KeReleaseSpinLock(&disk->EventSlot.Lock, oldIrql);
    KeReleaseSpinLock(&disk->InstanceLock, instanceIrql);

    if (!claimed) {
        return FALSE;
    }

    DiskCompleteEventSlot(
        DeviceExtension,
        (UCHAR)TargetId,
        &pending,
        Status,
        EventRecord);
    return TRUE;
}

/* 交付一条事件。没有挂起的 slot 时按 EventKind 分开记在 disk 上，等应用
   下一次 SubmitEventSlot 时交付；两种事件各自占一格，不会互相覆盖。
   latch 和取 slot 在同一个临界区里完成，避免应用刚装好 slot、事件随后才
   被记录，结果两边都以为对方会交付。ExpectedInstance 不再是当前实例时
   整条事件丢弃：target 复用后旧实例的 TargetRemoved/StopPending 没有意义。 */
VOID
DiskDeliverEventOrLatch(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 ExpectedInstance,
    _In_ ULONG EventKind,
    _In_ LONG EventStatus,
    _In_ UINT32 EventFlags
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    YUME_DISK_EVENT_SLOT_STATE pending;
    ULONG deliverKind;
    LONG deliverStatus;
    UINT32 deliverFlags;
    BOOLEAN latched;
    BOOLEAN deliver;
    KIRQL instanceIrql;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets) {
        return;
    }

    disk = &extension->Disk[TargetId];
    RtlZeroMemory(&pending, sizeof(pending));
    deliverKind = 0;
    deliverStatus = 0;
    deliverFlags = 0;
    latched = FALSE;
    deliver = FALSE;

    KeAcquireSpinLock(&disk->InstanceLock, &instanceIrql);
    if (!DiskInstanceIsCurrent(disk, ExpectedInstance)) {
        KeReleaseSpinLock(&disk->InstanceLock, instanceIrql);
        return;
    }

    KeAcquireSpinLock(&disk->EventSlot.Lock, &oldIrql);
    switch (EventKind) {
    case YumeDiskDiskEventStopPending:
        disk->PendingStopEventStatus = EventStatus;
        disk->PendingStopEventAttempt = (LONG)EventFlags;
        disk->PendingStopEvent = 1;
        latched = TRUE;
        break;
    case YumeDiskDiskEventTargetRemoved:
        disk->PendingTargetRemovedStatus = EventStatus;
        disk->PendingTargetRemoved = 1;
        latched = TRUE;
        break;
    default:
        break;
    }

    if (latched && DiskClaimPendingEventSlotLocked(disk, &pending)) {
        deliver = DiskTakeLatchedEventLocked(
            disk,
            &deliverKind,
            &deliverStatus,
            &deliverFlags);
    }
    KeReleaseSpinLock(&disk->EventSlot.Lock, oldIrql);
    KeReleaseSpinLock(&disk->InstanceLock, instanceIrql);

    if (deliver) {
        DiskCompleteClaimedEventSlot(
            DeviceExtension,
            TargetId,
            &pending,
            deliverKind,
            deliverStatus,
            deliverFlags);
    }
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
    YUME_DISK_EVENT_SLOT_STATE pending;
    ULONG latchedKind;
    LONG latchedStatus;
    UINT32 latchedFlags;
    KIRQL oldIrql;
    NTSTATUS status;
    BOOLEAN deliver;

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
    if (!DiskIsPresent(disk) || !disk->Configured) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    RtlZeroMemory(&pending, sizeof(pending));
    latchedKind = 0;
    latchedStatus = 0;
    latchedFlags = 0;
    deliver = FALSE;

    status = STATUS_PENDING;
    KeAcquireSpinLock(&disk->EventSlot.Lock, &oldIrql);
    if (DiskIsRemoving(disk) || !DiskIsPresent(disk) || !disk->Configured) {
        /* 入口检查通过后 target 刚被移除：不再挂新的 event slot，避免漏在
           移除清扫和本次提交之间。 */
        status = STATUS_DEVICE_NOT_CONNECTED;
    } else if (disk->EventSlot.PendingSrb != NULL ||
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

        /* 已经 latch 的事件立刻交付；槽和事件在同一个临界区里配对，事件
           不会落在两边都以为对方会处理的空档里。 */
        if (DiskTakeLatchedEventLocked(
                disk,
                &latchedKind,
                &latchedStatus,
                &latchedFlags)) {
            deliver = DiskClaimPendingEventSlotLocked(disk, &pending);
        }
    }
    KeReleaseSpinLock(&disk->EventSlot.Lock, oldIrql);

    if (deliver) {
        DiskCompleteClaimedEventSlot(
            DeviceExtension,
            slotDescriptor->TargetId,
            &pending,
            latchedKind,
            latchedStatus,
            latchedFlags);
    }

    return status;
}
