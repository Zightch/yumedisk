/*++
    core/state.c - 每个 target 的状态表与转移函数。

    规则（2026-12-06-driver-mainline.md §11.2、§11.3、§12.10）：
      - 表里只放生命周期 / 代次 / 介质视图标量 / 延迟位；不放模块计数；
      - 转移函数是唯一写者，只由控制器与它的执行体（作业、flush worker）调用；
      - 建盘提交时由表在锁内调用各模块的 ResetLocked：模块自己的状态自己写；
      - 数据面快速路径只调用 Admit（看 Lifecycle + 自己的计数 +1）。
--*/

#include "defs.h"

BOOLEAN
YdStateIsEmpty(
    _In_ YD_TARGET *Target)
{
    KIRQL OldIrql;
    BOOLEAN empty;

    KeAcquireSpinLock(&Target->Lock, &OldIrql);
    empty = (Target->Lifecycle == YdLifecycleEmpty);
    KeReleaseSpinLock(&Target->Lock, OldIrql);
    return empty;
}

BOOLEAN
YdStateIsPresent(
    _In_ YD_TARGET *Target)
{
    KIRQL OldIrql;
    BOOLEAN present;

    KeAcquireSpinLock(&Target->Lock, &OldIrql);
    present = (Target->Lifecycle == YdLifecycleReady) && Target->Configured;
    KeReleaseSpinLock(&Target->Lock, OldIrql);
    return present;
}

BOOLEAN
YdStateIsRemoving(
    _In_ YD_TARGET *Target)
{
    KIRQL OldIrql;
    BOOLEAN removing;

    KeAcquireSpinLock(&Target->Lock, &OldIrql);
    removing = (Target->Lifecycle == YdLifecycleRemoving);
    KeReleaseSpinLock(&Target->Lock, OldIrql);
    return removing;
}

BOOLEAN
YdStateEjectPending(
    _In_ YD_TARGET *Target)
{
    KIRQL OldIrql;
    BOOLEAN pending;

    KeAcquireSpinLock(&Target->Lock, &OldIrql);
    pending = Target->EjectPending;
    KeReleaseSpinLock(&Target->Lock, OldIrql);
    return pending;
}

VOID
YdStateGetGeometry(
    _In_ YD_TARGET *Target,
    _Out_ YD_GEOMETRY *Geometry)
{
    KIRQL OldIrql;

    KeAcquireSpinLock(&Target->Lock, &OldIrql);
    Geometry->SectorSize = Target->SectorSize;
    Geometry->ReadSplitBytes = Target->ReadSplitBytes;
    Geometry->SectorCount = Target->SectorCount;
    Geometry->ReadOnly = Target->ReadOnly;
    Geometry->Present = (Target->Lifecycle == YdLifecycleReady) && Target->Configured;
    KeReleaseSpinLock(&Target->Lock, OldIrql);
}

NTSTATUS
YdStateCommitCreate(
    _Inout_ YD_TARGET *Target,
    _In_ const YUMEDISK_CREATE_DISK *Create,
    _In_ ULONG64 MediaBase,
    _In_ ULONG64 MediaSize)
{
    NTSTATUS status = STATUS_SUCCESS;
    KIRQL OldIrql;

    KeAcquireSpinLock(&Target->Lock, &OldIrql);

    if (Target->Lifecycle == YdLifecycleReady) {
        status = STATUS_OBJECT_NAME_COLLISION;
    } else if (Target->Lifecycle != YdLifecycleEmpty) {
        status = STATUS_DEVICE_NOT_READY;
    } else {
        /* 受理即原子：资源已经准备好，这里只做一次不可失败的提交。
           三块模块在同一临界区里复位自己的私有状态（由模块自己写）。 */
        YdDataResetLocked(Target);
        YdEventResetLocked(Target);
        YdMediaResetLocked(Target);
        YdMediaSetViewLocked(Target, MediaBase, MediaSize);

        Target->SectorSize = Create->SectorSize;
        Target->ReadSplitBytes = Create->ReadSplitBytes;
        Target->SectorCount = Create->SectorCount;
        Target->ReadOnly = (Create->ReadOnly != 0) ? TRUE : FALSE;
        Target->Configured = TRUE;
        Target->SystemConfirmed = FALSE;
        Target->UaPending = FALSE;
        Target->EjectPending = FALSE;
        Target->ResetPaused = FALSE;
        Target->StopAckWaiting = FALSE;
        Target->StopAckStatus = STATUS_SUCCESS;
        Target->Lifecycle = YdLifecycleReady;
    }

    KeReleaseSpinLock(&Target->Lock, OldIrql);
    return status;
}

BOOLEAN
YdStateBeginRemove(
    _Inout_ YD_TARGET *Target)
{
    KIRQL OldIrql;
    BOOLEAN began = FALSE;

    KeAcquireSpinLock(&Target->Lock, &OldIrql);

    if (Target->Lifecycle == YdLifecycleReady) {
        Target->Configured = FALSE;
        Target->ReadOnly = FALSE;
        Target->UaPending = FALSE;
        Target->EjectPending = FALSE;
        Target->StopAckWaiting = FALSE;
        Target->Lifecycle = YdLifecycleRemoving;
        began = TRUE;
    }

    KeReleaseSpinLock(&Target->Lock, OldIrql);
    return began;
}

/* 拆除收口：Removing -> Empty，并把等这次拆除完成的队列单元摘下来交给调用方。
   返回 TRUE 表示确实完成了转移（等待方由调用方在锁外完成）。 */
BOOLEAN
YdStateFinishRemove(
    _Inout_ YD_TARGET *Target,
    _Out_ PLIST_ENTRY Waiters)
{
    KIRQL OldIrql;
    BOOLEAN finished = FALSE;

    InitializeListHead(Waiters);

    KeAcquireSpinLock(&Target->Lock, &OldIrql);
    if (Target->Lifecycle == YdLifecycleRemoving) {
        Target->Lifecycle = YdLifecycleEmpty;
        Target->Configured = FALSE;
        Target->SystemConfirmed = FALSE;
        Target->ResetPaused = FALSE;

        while (!IsListEmpty(&Target->RemoveWaiters)) {
            PLIST_ENTRY entry = RemoveHeadList(&Target->RemoveWaiters);
            InsertTailList(Waiters, entry);
        }
        finished = TRUE;
    }
    KeReleaseSpinLock(&Target->Lock, OldIrql);

    return finished;
}

VOID
YdStateSetSystemConfirmed(
    _Inout_ YD_TARGET *Target)
{
    KIRQL OldIrql;

    KeAcquireSpinLock(&Target->Lock, &OldIrql);
    if ((Target->Lifecycle == YdLifecycleReady) && Target->Configured) {
        Target->SystemConfirmed = TRUE;
    }
    KeReleaseSpinLock(&Target->Lock, OldIrql);
}

BOOLEAN
YdStateNotifyDataChanged(
    _Inout_ YD_TARGET *Target)
{
    KIRQL OldIrql;
    BOOLEAN ok = FALSE;

    KeAcquireSpinLock(&Target->Lock, &OldIrql);
    if ((Target->Lifecycle == YdLifecycleReady) && Target->Configured) {
        Target->UaPending = TRUE;
        ok = TRUE;
    }
    KeReleaseSpinLock(&Target->Lock, OldIrql);
    return ok;
}

BOOLEAN
YdStateConsumeUa(
    _Inout_ YD_TARGET *Target)
{
    KIRQL OldIrql;
    BOOLEAN hit;

    KeAcquireSpinLock(&Target->Lock, &OldIrql);
    hit = Target->UaPending;
    Target->UaPending = FALSE;
    KeReleaseSpinLock(&Target->Lock, OldIrql);
    return hit;
}

VOID
YdStateBeginEject(
    _Inout_ YD_TARGET *Target,
    _Out_ ULONG *Attempt,
    _Out_ ULONG64 *Watermark)
{
    KIRQL OldIrql;
    ULONG attempt = 0;
    ULONG64 watermark = 0;

    /* 置 EjectPending 与取水位在同一个临界区：flush 水位覆盖已经受理的写。 */
    KeAcquireSpinLock(&Target->Lock, &OldIrql);
    Target->EjectPending = TRUE;
    Target->StopAttempt++;
    if (Target->StopAttempt == 0) {
        Target->StopAttempt = 1;
    }
    attempt = Target->StopAttempt;
    Target->StopAckWaiting = FALSE;
    Target->StopAckStatus = STATUS_SUCCESS;
    watermark = (ULONG64)InterlockedCompareExchange64(
        (volatile LONG64 *)&Target->Adapter->NextEventId, 0, 0);
    KeReleaseSpinLock(&Target->Lock, OldIrql);

    *Attempt = attempt;
    *Watermark = watermark;
}

BOOLEAN
YdStateBeginEjectAnswerWait(
    _Inout_ YD_TARGET *Target,
    _In_ ULONG Attempt)
{
    KIRQL OldIrql;
    BOOLEAN ok = FALSE;

    KeAcquireSpinLock(&Target->Lock, &OldIrql);
    if (Target->EjectPending && (Target->StopAttempt == Attempt)) {
        Target->StopAckWaiting = TRUE;
        Target->StopAckStatus = STATUS_SUCCESS;
        ok = TRUE;
    }
    KeReleaseSpinLock(&Target->Lock, OldIrql);
    return ok;
}

BOOLEAN
YdStateAcceptEjectAnswer(
    _Inout_ YD_TARGET *Target,
    _In_ ULONG Attempt,
    _In_ NTSTATUS Status)
{
    KIRQL OldIrql;
    BOOLEAN accepted = FALSE;

    KeAcquireSpinLock(&Target->Lock, &OldIrql);
    if (Target->StopAckWaiting && (Target->StopAttempt == Attempt)) {
        Target->StopAckWaiting = FALSE;
        Target->StopAckStatus = Status;
        accepted = TRUE;
    }
    KeReleaseSpinLock(&Target->Lock, OldIrql);

    /* 唤醒方是回 ack 的应用；等待方是 flush worker 的弹出作业。 */
    if (accepted) {
        KeSetEvent(&Target->EjectAckEvent, IO_NO_INCREMENT, FALSE);
    }
    return accepted;
}

NTSTATUS
YdStateEjectAnswerStatus(
    _In_ YD_TARGET *Target)
{
    KIRQL OldIrql;
    NTSTATUS status;

    KeAcquireSpinLock(&Target->Lock, &OldIrql);
    status = Target->StopAckStatus;
    KeReleaseSpinLock(&Target->Lock, OldIrql);
    return status;
}

VOID
YdStateFinishEject(
    _Inout_ YD_TARGET *Target,
    _In_ BOOLEAN Success)
{
    KIRQL OldIrql;

    KeAcquireSpinLock(&Target->Lock, &OldIrql);
    Target->StopAckWaiting = FALSE;
    if (!Success) {
        Target->EjectPending = FALSE;
    }
    KeReleaseSpinLock(&Target->Lock, OldIrql);
}

VOID
YdStateBeginReset(
    _Inout_ YD_TARGET *Target)
{
    KIRQL OldIrql;

    KeAcquireSpinLock(&Target->Lock, &OldIrql);
    Target->ResetPaused = TRUE;
    KeReleaseSpinLock(&Target->Lock, OldIrql);
}

VOID
YdStateEndReset(
    _Inout_ YD_TARGET *Target)
{
    KIRQL OldIrql;

    KeAcquireSpinLock(&Target->Lock, &OldIrql);
    Target->ResetPaused = FALSE;
    KeReleaseSpinLock(&Target->Lock, OldIrql);
}

/* 聚合信号：资源计数变化后重算聚合，等待方醒来重查谓词。
   信号只是"可能变了"，不是状态本身（mainline §13.1）。 */
VOID
YdStateSignalProgress(
    _Inout_ YD_TARGET *Target)
{
    KeSetEvent(&Target->Adapter->FlushProgress, IO_NO_INCREMENT, FALSE);
}

/* 调用方已持 TargetLock：KeSetEvent 允许在自旋锁内调用。 */
VOID
YdStateSignalProgressLocked(
    _Inout_ YD_TARGET *Target)
{
    KeSetEvent(&Target->Adapter->FlushProgress, IO_NO_INCREMENT, FALSE);
}
