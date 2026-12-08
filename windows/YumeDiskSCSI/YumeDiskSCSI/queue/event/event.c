/*++
    queue/event/event.c - 每 target 一个事件槽。

    StopPending 与 TargetRemoved 分别 latch；同一 target 同时有两者时先交付
    StopPending。交付把 16 字节 YUMEDISK_DISK_EVENT 写进 Slot.KernelVa，之后
    不再使用该地址；完成回调在锁外调用。

    事件面是唯一写 Target->Events.* 的地方：状态 Running/Closing/Closed、
    Pending、槽与两个 latch；关面后只报告 YD_EVT_EVENT_TERMINATED。
--*/

#include "../../core/defs.h"

static
VOID
YdEventWriteRecord(
    _In_ ULONG64 KernelVa,
    _In_ ULONG Kind,
    _In_ ULONG Flags,
    _In_ NTSTATUS Status)
{
    PYUMEDISK_DISK_EVENT record = (PYUMEDISK_DISK_EVENT)(ULONG_PTR)KernelVa;

    record->EventKind = Kind;
    record->Flags = Flags;
    record->Status = Status;
    record->Reserved0 = 0;
}

/* 取一个已 latch 的事件（StopPending 优先）。调用方持有 TargetLock。 */
static
BOOLEAN
YdEventTakeLatchedLocked(
    _Inout_ YD_TARGET *Target,
    _Out_ ULONG *Kind,
    _Out_ ULONG *Flags,
    _Out_ NTSTATUS *Status)
{
    if (Target->Events.Slot.StopPendingLatched) {
        Target->Events.Slot.StopPendingLatched = FALSE;
        *Kind = (ULONG)YumeDiskDiskEventStopPending;
        *Flags = Target->Events.Slot.StopPendingAttempt;
        *Status = STATUS_SUCCESS;
        return TRUE;
    }

    if (Target->Events.Slot.TargetRemovedLatched) {
        Target->Events.Slot.TargetRemovedLatched = FALSE;
        *Kind = (ULONG)YumeDiskDiskEventTargetRemoved;
        *Flags = 0;
        *Status = STATUS_DEVICE_DOES_NOT_EXIST;
        return TRUE;
    }

    return FALSE;
}

/* 有挂起槽时交付；否则 latch。调用方持有 TargetLock。 */
static
VOID
YdEventOfferLocked(
    _Inout_ YD_TARGET *Target,
    _In_ ULONG Kind,
    _In_ ULONG Flags,
    _In_ NTSTATUS Status,
    _Out_ YD_EVENT_DONE *Done)
{
    YD_EVENT_SLOT *slot = &Target->Events.Slot;

    if (!slot->Pending) {
        if (Kind == (ULONG)YumeDiskDiskEventStopPending) {
            slot->StopPendingLatched = TRUE;
            slot->StopPendingAttempt = Flags;
        } else {
            slot->TargetRemovedLatched = TRUE;
        }
        return;
    }

    /* 已有 latch 的事件时先交付它，新事件再 latch：保证 StopPending
       先于 TargetRemoved 交付，两者互不覆盖。 */
    if (slot->StopPendingLatched || slot->TargetRemovedLatched) {
        ULONG latchedKind = 0;
        ULONG latchedFlags = 0;
        NTSTATUS latchedStatus = STATUS_SUCCESS;

        if (YdEventTakeLatchedLocked(Target, &latchedKind, &latchedFlags, &latchedStatus)) {
            YdEventWriteRecord(slot->KernelVa, latchedKind, latchedFlags, latchedStatus);

            slot->Pending = FALSE;
            if (Target->Events.Pending > 0) {
                Target->Events.Pending--;
            }

            Done->Valid = TRUE;
            Done->CompletionContext = slot->CompletionContext;
            Done->Token = slot->Token;
            Done->CompletionRoutine = slot->CompletionRoutine;
            Done->Status = latchedStatus;
        }

        if (Kind == (ULONG)YumeDiskDiskEventStopPending) {
            slot->StopPendingLatched = TRUE;
            slot->StopPendingAttempt = Flags;
        } else {
            slot->TargetRemovedLatched = TRUE;
        }
        return;
    }

    YdEventWriteRecord(slot->KernelVa, Kind, Flags, Status);

    slot->Pending = FALSE;
    if (Target->Events.Pending > 0) {
        Target->Events.Pending--;
    }

    Done->Valid = TRUE;
    Done->CompletionContext = slot->CompletionContext;
    Done->Token = slot->Token;
    Done->CompletionRoutine = slot->CompletionRoutine;
    Done->Status = Status;
}

static
VOID
YdEventFinish(
    _In_ const YD_EVENT_DONE *Done)
{
    if (!Done->Valid) {
        return;
    }
    if (Done->CompletionRoutine != 0) {
        PYUMEDISK_CONTROL_COMPLETE_ROUTINE routine =
            (PYUMEDISK_CONTROL_COMPLETE_ROUTINE)(ULONG_PTR)Done->CompletionRoutine;
        routine(Done->CompletionContext, Done->Token, Done->Status);
    }
}

NTSTATUS
YdEventSubmitSlot(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ UINT64 CompletionRoutine)
{
    PYUMEDISK_SUBMIT_EVENT_SLOT request;
    PYUMEDISK_EVENT_SLOT_DESCRIPTOR slot;
    YD_TARGET *target;
    NTSTATUS status;
    ULONG payloadLength = 0;
    KIRQL oldIrql;
    YD_EVENT_DONE done;

    done.Valid = FALSE;

    status = YdValidateHeader(Message, MessageSize, &payloadLength);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (payloadLength != YUMEDISK_SUBMIT_EVENT_SLOT_BASE_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((YUMEDISK_MESSAGE_BASE_SIZE + payloadLength) > MessageSize) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Message->Header.TargetId > YD_MAX_USABLE_TARGET) {
        return STATUS_INVALID_PARAMETER;
    }

    request = (PYUMEDISK_SUBMIT_EVENT_SLOT)Message->Payload;
    slot = &request->Slot;

    if ((slot->SlotId == 0) ||
        (slot->TargetId != Message->Header.TargetId) ||
        (slot->KernelVa == 0) ||
        (slot->Capacity < sizeof(YUMEDISK_DISK_EVENT)) ||
        (slot->Flags != 0)) {
        return STATUS_INVALID_PARAMETER;
    }

    target = &Adapter->Targets[Message->Header.TargetId];

    KeAcquireSpinLock(&target->Lock, &oldIrql);

    if ((target->Lifecycle != YdLifecycleReady) || !target->Configured) {
        KeReleaseSpinLock(&target->Lock, oldIrql);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    if (target->Events.Slot.Pending) {
        KeReleaseSpinLock(&target->Lock, oldIrql);
        return STATUS_DEVICE_BUSY;
    }

    target->Events.Slot.Pending = TRUE;
    target->Events.Slot.KernelVa = slot->KernelVa;
    target->Events.Slot.Capacity = slot->Capacity;
    target->Events.Slot.CompletionContext = CompletionContext;
    target->Events.Slot.Token = Token;
    target->Events.Slot.CompletionRoutine = CompletionRoutine;
    target->Events.Pending++;

    {
        ULONG kind;
        ULONG flags;
        NTSTATUS eventStatus;

        if (YdEventTakeLatchedLocked(target, &kind, &flags, &eventStatus)) {
            YdEventWriteRecord(slot->KernelVa, kind, flags, eventStatus);
            target->Events.Slot.Pending = FALSE;
            target->Events.Pending--;

            done.Valid = TRUE;
            done.CompletionContext = CompletionContext;
            done.Token = Token;
            done.CompletionRoutine = CompletionRoutine;
            done.Status = eventStatus;
        }
    }

    KeReleaseSpinLock(&target->Lock, oldIrql);

    if (done.Valid) {
        /* 当场结算：事件已经写进 KernelVa，返回非 PENDING 表示不会再有回调。
           这里不能再调完成例程，否则同一个 token 会被结算两次。 */
        return STATUS_SUCCESS;
    }

    return STATUS_PENDING;
}

/* 适配器初始化：对象构造后调用一次，此时还没有并发。 */
VOID
YdEventInit(
    _Inout_ YD_TARGET *Target)
{
    YdEventResetLocked(Target);
}

/* 锁内：为一个新代次复位事件面私有状态。由状态表在提交建盘时调用。 */
VOID
YdEventResetLocked(
    _Inout_ YD_TARGET *Target)
{
    RtlZeroMemory(&Target->Events.Slot, sizeof(Target->Events.Slot));
    Target->Events.Pending = 0;
    Target->Events.State = YdModuleRunning;
}

/* 关事件面：自己的槽与 latch 自己撤，强制完成当前等待者，不等外部。 */
VOID
YdEventClose(
    _Inout_ YD_TARGET *Target,
    _In_ NTSTATUS Status)
{
    KIRQL oldIrql;
    BOOLEAN report = FALSE;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    if (Target->Events.State == YdModuleRunning) {
        Target->Events.State = YdModuleClosing;
    }
    KeReleaseSpinLock(&Target->Lock, oldIrql);

    YdEventCancelSlot(Target, Status, TRUE);

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    if ((Target->Events.State == YdModuleClosing) &&
        (Target->Events.Pending == 0)) {
        Target->Events.State = YdModuleClosed;
        report = (Target->Lifecycle == YdLifecycleRemoving);
    }
    KeReleaseSpinLock(&Target->Lock, oldIrql);

    if (report) {
        YdControllerNotify(Target->Adapter, Target->Index, YD_EVT_EVENT_TERMINATED);
    }
}

VOID
YdEventLatchStopPending(
    _Inout_ YD_TARGET *Target,
    _In_ ULONG Attempt)
{
    KIRQL oldIrql;
    YD_EVENT_DONE done;

    done.Valid = FALSE;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    YdEventOfferLocked(Target,
                       (ULONG)YumeDiskDiskEventStopPending,
                       Attempt,
                       STATUS_SUCCESS,
                       &done);
    KeReleaseSpinLock(&Target->Lock, oldIrql);

    YdEventFinish(&done);
}

VOID
YdEventLatchTargetRemoved(
    _Inout_ YD_TARGET *Target)
{
    KIRQL oldIrql;
    YD_EVENT_DONE done;

    done.Valid = FALSE;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    YdEventOfferLocked(Target,
                       (ULONG)YumeDiskDiskEventTargetRemoved,
                       0,
                       STATUS_DEVICE_DOES_NOT_EXIST,
                       &done);
    KeReleaseSpinLock(&Target->Lock, oldIrql);

    YdEventFinish(&done);
}

VOID
YdEventDropLatches(
    _Inout_ YD_TARGET *Target,
    _In_ BOOLEAN StopPendingOnly)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    Target->Events.Slot.StopPendingLatched = FALSE;
    if (!StopPendingOnly) {
        Target->Events.Slot.TargetRemovedLatched = FALSE;
    }
    KeReleaseSpinLock(&Target->Lock, oldIrql);
}

VOID
YdEventCancelSlot(
    _Inout_ YD_TARGET *Target,
    _In_ NTSTATUS Status,
    _In_ BOOLEAN DropLatches)
{
    KIRQL oldIrql;
    YD_EVENT_DONE done;

    done.Valid = FALSE;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);

    if (Target->Events.Slot.Pending) {
        done.Valid = TRUE;
        done.CompletionContext = Target->Events.Slot.CompletionContext;
        done.Token = Target->Events.Slot.Token;
        done.CompletionRoutine = Target->Events.Slot.CompletionRoutine;
        done.Status = Status;

        Target->Events.Slot.Pending = FALSE;
        if (Target->Events.Pending > 0) {
            Target->Events.Pending--;
        }
    }

    Target->Events.Slot.StopPendingLatched = FALSE;
    if (DropLatches) {
        Target->Events.Slot.TargetRemovedLatched = FALSE;
    }

    KeReleaseSpinLock(&Target->Lock, oldIrql);

    YdEventFinish(&done);
}
