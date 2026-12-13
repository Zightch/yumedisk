/*++
    queue/event/event.c - 每 adapter 事件通道。

    单单元模型：miniport 只产生 StopRequest（安全弹出）；TargetRemoved 由
    KMDF 生成。记录里的 DiskHandle 一律写 0，KMDF 交付应用前改写为盘句柄。

    一个挂起提交 + 一个定长记录队列；有提交时交付队头并完成它，没有提交时
    留在队列里。全部状态由 Adapter->EventLock 保护，完成回调在锁外调用。
--*/

#include "../../core/defs.h"

typedef struct _YD_EVENT_DONE {
    BOOLEAN Valid;
    UINT64 CompletionContext;
    UINT64 Token;
    UINT64 CompletionRoutine;
    NTSTATUS Status;
} YD_EVENT_DONE;

static
VOID
YdEventWriteRecord(
    _In_ ULONG64 KernelVa,
    _In_ const YD_EVENT_RECORD *Record)
{
    PYUMEDISK_DISK_EVENT record = (PYUMEDISK_DISK_EVENT)(ULONG_PTR)KernelVa;

    record->EventKind = Record->Kind;
    record->Flags = Record->Flags;
    record->Status = Record->Status;
    record->DiskHandle = Record->DiskHandle;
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

/* 把队头记录写进挂起提交并完成它。调用方持有 EventLock 且提交挂起。 */
static
VOID
YdEventDeliverLocked(
    _Inout_ YD_EVENT_CHANNEL *Channel,
    _Out_ YD_EVENT_DONE *Done)
{
    ULONG index = Channel->Head;
    YD_EVENT_RECORD *record = &Channel->Records[index];

    Channel->Head = (index + 1) % YD_EVENT_RECORD_MAX;
    Channel->Count--;

    YdEventWriteRecord(Channel->Submission.KernelVa, record);

    Done->Valid = TRUE;
    Done->CompletionContext = Channel->Submission.CompletionContext;
    Done->Token = Channel->Submission.Token;
    Done->CompletionRoutine = Channel->Submission.CompletionRoutine;
    /* 完成码只表示记录已经交付；记录语义在 KernelVa 里。 */
    Done->Status = STATUS_SUCCESS;

    Channel->Submission.Pending = FALSE;
}

static
VOID
YdEventPost(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG Kind,
    _In_ ULONG Flags,
    _In_ NTSTATUS Status)
{
    YD_EVENT_CHANNEL *channel = &Adapter->EventChannel;
    YD_EVENT_RECORD record;
    YD_EVENT_DONE done;
    KIRQL oldIrql;

    record.Kind = Kind;
    record.Flags = Flags;
    record.Status = Status;
    record.DiskHandle = YD_TARGET_ID;

    done.Valid = FALSE;

    KeAcquireSpinLock(&Adapter->EventLock, &oldIrql);

    if (channel->Closed) {
        KeReleaseSpinLock(&Adapter->EventLock, oldIrql);
        return;
    }

    if (channel->Submission.Pending && (channel->Count == 0)) {
        YdEventWriteRecord(channel->Submission.KernelVa, &record);

        done.Valid = TRUE;
        done.CompletionContext = channel->Submission.CompletionContext;
        done.Token = channel->Submission.Token;
        done.CompletionRoutine = channel->Submission.CompletionRoutine;
        done.Status = STATUS_SUCCESS;

        channel->Submission.Pending = FALSE;
    } else if (channel->Count < YD_EVENT_RECORD_MAX) {
        ULONG index = (channel->Head + channel->Count) % YD_EVENT_RECORD_MAX;

        channel->Records[index] = record;
        channel->Count++;
    } else {
        channel->Faulted = TRUE;
    }

    KeReleaseSpinLock(&Adapter->EventLock, oldIrql);

    YdEventFinish(&done);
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
    YD_EVENT_CHANNEL *channel;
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

    request = (PYUMEDISK_SUBMIT_EVENT_SLOT)Message->Payload;
    slot = &request->Slot;

    /* 会话级通道：Header.DiskHandle 与保留字必须为 0，记录自己带 DiskHandle。 */
    if ((slot->SlotId == 0) ||
        (slot->DiskHandle != YD_TARGET_ID) ||
        (slot->Reserved0 != 0) ||
        (slot->KernelVa == 0) ||
        (slot->Capacity < sizeof(YUMEDISK_DISK_EVENT)) ||
        (slot->Flags != 0)) {
        return STATUS_INVALID_PARAMETER;
    }

    channel = &Adapter->EventChannel;

    KeAcquireSpinLock(&Adapter->EventLock, &oldIrql);

    if (channel->Closed) {
        KeReleaseSpinLock(&Adapter->EventLock, oldIrql);
        return STATUS_DEVICE_NOT_READY;
    }

    if (channel->Submission.Pending) {
        KeReleaseSpinLock(&Adapter->EventLock, oldIrql);
        return STATUS_DEVICE_BUSY;
    }

    if (channel->Faulted) {
        channel->Faulted = FALSE;
        KeReleaseSpinLock(&Adapter->EventLock, oldIrql);
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    channel->Submission.Pending = TRUE;
    channel->Submission.KernelVa = slot->KernelVa;
    channel->Submission.Capacity = slot->Capacity;
    channel->Submission.CompletionContext = CompletionContext;
    channel->Submission.Token = Token;
    channel->Submission.CompletionRoutine = CompletionRoutine;

    if (channel->Count > 0) {
        YdEventDeliverLocked(channel, &done);
    }

    KeReleaseSpinLock(&Adapter->EventLock, oldIrql);

    if (done.Valid) {
        /* 当场结算：记录已经写进 KernelVa，返回非 PENDING 表示不会再有回调。 */
        return STATUS_SUCCESS;
    }

    return STATUS_PENDING;
}

VOID
YdEventInitChannel(
    _Inout_ YD_ADAPTER *Adapter)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Adapter->EventLock, &oldIrql);
    RtlZeroMemory(&Adapter->EventChannel, sizeof(Adapter->EventChannel));
    KeReleaseSpinLock(&Adapter->EventLock, oldIrql);
}

VOID
YdEventCloseChannel(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ NTSTATUS Status)
{
    YD_EVENT_CHANNEL *channel = &Adapter->EventChannel;
    YD_EVENT_DONE done;
    KIRQL oldIrql;

    done.Valid = FALSE;

    KeAcquireSpinLock(&Adapter->EventLock, &oldIrql);

    if (channel->Submission.Pending) {
        done.Valid = TRUE;
        done.CompletionContext = channel->Submission.CompletionContext;
        done.Token = channel->Submission.Token;
        done.CompletionRoutine = channel->Submission.CompletionRoutine;
        done.Status = Status;
        channel->Submission.Pending = FALSE;
    }

    channel->Head = 0;
    channel->Count = 0;
    channel->Faulted = FALSE;
    channel->Closed = TRUE;

    KeReleaseSpinLock(&Adapter->EventLock, oldIrql);

    YdEventFinish(&done);
}

VOID
YdEventPostStopRequest(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG Attempt)
{
    YdEventPost(Adapter,
                (ULONG)YumeDiskDiskEventStopRequest,
                Attempt,
                STATUS_SUCCESS);
}

/* 弹出失败：撤掉还没写进提交的 StopRequest；已经交付的收不回来，
   由 attempt 号让迟到的 ack 被拒绝。 */
VOID
YdEventWithdrawStopRequest(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG Attempt)
{
    YD_EVENT_CHANNEL *channel = &Adapter->EventChannel;
    KIRQL oldIrql;
    ULONG index;

    KeAcquireSpinLock(&Adapter->EventLock, &oldIrql);

    for (index = 0; index < channel->Count; index++) {
        ULONG pos = (channel->Head + index) % YD_EVENT_RECORD_MAX;
        YD_EVENT_RECORD *record = &channel->Records[pos];

        if ((record->Kind == (ULONG)YumeDiskDiskEventStopRequest) &&
            (record->Flags == Attempt)) {
            ULONG move;

            for (move = index; (move + 1) < channel->Count; move++) {
                ULONG from = (channel->Head + move + 1) % YD_EVENT_RECORD_MAX;
                ULONG to = (channel->Head + move) % YD_EVENT_RECORD_MAX;

                channel->Records[to] = channel->Records[from];
            }
            channel->Count--;
            break;
        }
    }

    KeReleaseSpinLock(&Adapter->EventLock, oldIrql);
}
