/*++
    queue/event/event.c - 会话级事件通道。

    每会话一个挂起提交（KernelVa / Capacity / CompletionContext / Token /
    CompletionRoutine）+ 一个定长记录队列。命令 SubmitEventSlot 是会话级的：
    描述符里的 TargetId / Reserved0 必须为 0，记录自身的 TargetId 随每条
    YUMEDISK_DISK_EVENT 交付。

    记录按 FIFO 顺序追加与交付：有挂起提交时取队头写进 KernelVa，并完成该
    提交；没有提交时留在队列里。全局生命周期队列保证同一时刻只有一个弹出
    作业，等 ack 时队列非空、新的系统弹出直接 BUSY，所以同一 target 不会
    积压多条 StopPending。队列按“每 target 一条 TargetRemoved + 一条
    StopPending”定长（YD_EVENT_RECORD_MAX）。

    TargetRemovedPending[target] 的寿命：
      - 每次投递一条 TargetRemoved（入队或直接写进提交）时置位；
      - 下一次 SubmitEventSlot 被受理时清零——应用处理完上一条记录才会重投，
        所以这次提交就是它的“消费确认”；
      - 会话关闭 / 适配器卸载全清，并把通道置为 Closed：关闭后到达的记录
        直接丢弃，不会漏进下一次会话；下一次 attach 复位通道。
    Create 的前置条件读这一位：旧盘的系统移除事件还没被应用消费时，不允许
    在同一 target 上建新盘（否则应用会按 TargetId 把旧事件套到新盘上）。

    全部状态由 AdapterLock 保护；完成回调在锁外调用。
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
    record->TargetId = Record->TargetId;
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

/* 记录已经写进提交：记下它，等下一次提交确认。调用方持有 AdapterLock。 */
static
VOID
YdEventRecordDeliveredLocked(
    _Inout_ YD_EVENT_CHANNEL *Channel,
    _In_ const YD_EVENT_RECORD *Record)
{
    if ((Record->Kind == (ULONG)YumeDiskDiskEventTargetRemoved) &&
        (Record->TargetId < YD_MAX_TARGETS)) {
        Channel->TargetRemovedPending[Record->TargetId] = TRUE;
        Channel->LastRemovedTarget = Record->TargetId;
        Channel->LastRemovedValid = TRUE;
    }
}

/* 把队头记录写进挂起提交并完成它。调用方持有 AdapterLock 且提交挂起。 */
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
    YdEventRecordDeliveredLocked(Channel, record);

    Done->Valid = TRUE;
    Done->CompletionContext = Channel->Submission.CompletionContext;
    Done->Token = Channel->Submission.Token;
    Done->CompletionRoutine = Channel->Submission.CompletionRoutine;
    /* 提交的完成状态是传输结果，不是记录语义。记录自己的 Status 已经写进
       KernelVa；把 TargetRemoved 的 STATUS_DEVICE_DOES_NOT_EXIST 当成 IOCTL
       完成码会让应用把“收到事件”误判成传输失败并断开会话。 */
    Done->Status = STATUS_SUCCESS;

    Channel->Submission.Pending = FALSE;
}

/* 投递一条记录：有挂起提交且没有积压时直接交付，否则按 FIFO 追加到队尾。
   会话关闭后到达的记录直接丢弃（见 Closed）。 */
static
VOID
YdEventPost(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG Kind,
    _In_ ULONG Flags,
    _In_ NTSTATUS Status,
    _In_ ULONG TargetId)
{
    YD_EVENT_CHANNEL *channel = &Adapter->EventChannel;
    YD_EVENT_RECORD record;
    YD_EVENT_DONE done;
    KIRQL oldIrql;

    if (TargetId >= YD_MAX_TARGETS) {
        return;
    }

    record.Kind = Kind;
    record.Flags = Flags;
    record.Status = Status;
    record.TargetId = TargetId;

    done.Valid = FALSE;

    KeAcquireSpinLock(&Adapter->AdapterLock, &oldIrql);

    if (channel->Closed) {
        /* 会话已关：记录直接丢弃，不能漏进下一次会话。 */
        KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);
        return;
    }

    if ((Kind == (ULONG)YumeDiskDiskEventTargetRemoved) &&
        !channel->TargetRemovedPending[TargetId]) {
        /* 记录一旦存在就不允许在同一 target 上建新盘，直到应用消费它。 */
        channel->TargetRemovedPending[TargetId] = TRUE;
    }

    if (channel->Submission.Pending && (channel->Count == 0)) {
        /* 没有积压：记录直接写进挂起的提交，投递即完成。 */
        YdEventWriteRecord(channel->Submission.KernelVa, &record);
        YdEventRecordDeliveredLocked(channel, &record);

        done.Valid = TRUE;
        done.CompletionContext = channel->Submission.CompletionContext;
        done.Token = channel->Submission.Token;
        done.CompletionRoutine = channel->Submission.CompletionRoutine;
        /* 同 YdEventDeliverLocked：完成码只表示记录已交付。 */
        done.Status = STATUS_SUCCESS;

        channel->Submission.Pending = FALSE;
    } else if (channel->Count < YD_EVENT_RECORD_MAX) {
        ULONG index = (channel->Head + channel->Count) % YD_EVENT_RECORD_MAX;

        channel->Records[index] = record;
        channel->Count++;
    } else {
        /* 定长队列按每 target 两条记录构造；全局生命周期队列保证同一时刻只有
           一个弹出作业，同一 target 不会积压多条 StopPending，正常路径不可能
           满。真的满了按会话故障处理：丢弃这条记录，下一次提交当场以
           STATUS_DEVICE_NOT_CONNECTED 结束，应用据此重建会话。 */
        channel->Faulted = TRUE;
    }

    KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);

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

    /* 会话级通道：target 与保留字必须为 0，记录自己带 TargetId。 */
    if ((slot->SlotId == 0) ||
        (slot->TargetId != 0) ||
        (slot->Reserved0 != 0) ||
        (slot->KernelVa == 0) ||
        (slot->Capacity < sizeof(YUMEDISK_DISK_EVENT)) ||
        (slot->Flags != 0)) {
        return STATUS_INVALID_PARAMETER;
    }

    channel = &Adapter->EventChannel;

    KeAcquireSpinLock(&Adapter->AdapterLock, &oldIrql);

    if (channel->Submission.Pending) {
        KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);
        return STATUS_DEVICE_BUSY;
    }

    if (channel->Faulted) {
        /* 记录队列曾经溢出：按会话故障处理，这次提交当场失败。 */
        channel->Faulted = FALSE;
        KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    /* 上一次提交受理了 TargetRemoved；应用处理完才重投，这一投就是消费确认。 */
    if (channel->LastRemovedValid) {
        if (channel->LastRemovedTarget < YD_MAX_TARGETS) {
            channel->TargetRemovedPending[channel->LastRemovedTarget] = FALSE;
        }
        channel->LastRemovedValid = FALSE;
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

    KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);

    if (done.Valid) {
        /* 当场结算：记录已经写进 KernelVa，返回非 PENDING 表示不会再有回调。
           这里不能再调完成例程，否则同一个 token 会被结算两次。 */
        return STATUS_SUCCESS;
    }

    return STATUS_PENDING;
}

/* 适配器初始化 / 新会话 attach：清 Closed、队列与所有 pending。
   AdapterLock 在适配器初始化里已经建立，本函数可以在两处调用。 */
VOID
YdEventInitChannel(
    _Inout_ YD_ADAPTER *Adapter)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Adapter->AdapterLock, &oldIrql);
    RtlZeroMemory(&Adapter->EventChannel, sizeof(Adapter->EventChannel));
    KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);
}

/* 会话关闭 / 适配器卸载：无条件完成挂起提交，丢弃未交付记录，清所有 pending。 */
VOID
YdEventCloseChannel(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ NTSTATUS Status)
{
    YD_EVENT_CHANNEL *channel = &Adapter->EventChannel;
    YD_EVENT_DONE done;
    KIRQL oldIrql;

    done.Valid = FALSE;

    KeAcquireSpinLock(&Adapter->AdapterLock, &oldIrql);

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
    channel->LastRemovedValid = FALSE;
    RtlZeroMemory(channel->TargetRemovedPending,
                  sizeof(channel->TargetRemovedPending));

    /* 关闭后到达的记录直接丢弃，避免 StopPending / TargetRemoved 漏进下一次会话；
       attach 时 YdEventInitChannel 清位。 */
    channel->Closed = TRUE;

    KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);

    YdEventFinish(&done);
}

VOID
YdEventPostTargetRemoved(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG TargetId)
{
    YdEventPost(Adapter,
                (ULONG)YumeDiskDiskEventTargetRemoved,
                0,
                STATUS_DEVICE_DOES_NOT_EXIST,
                TargetId);
}

VOID
YdEventPostStopPending(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG TargetId,
    _In_ ULONG Attempt)
{
    YdEventPost(Adapter,
                (ULONG)YumeDiskDiskEventStopPending,
                Attempt,
                STATUS_SUCCESS,
                TargetId);
}

/* 弹出失败 / 超时：撤掉还没写进提交的 StopPending（已经交付给应用的那条
   收不回来，由 attempt 号让迟到的 ack 被拒绝）。 */
VOID
YdEventWithdrawStopPending(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG TargetId,
    _In_ ULONG Attempt)
{
    YD_EVENT_CHANNEL *channel = &Adapter->EventChannel;
    KIRQL oldIrql;
    ULONG index;

    KeAcquireSpinLock(&Adapter->AdapterLock, &oldIrql);

    for (index = 0; index < channel->Count; index++) {
        ULONG slot = (channel->Head + index) % YD_EVENT_RECORD_MAX;
        YD_EVENT_RECORD *record = &channel->Records[slot];

        if ((record->Kind == (ULONG)YumeDiskDiskEventStopPending) &&
            (record->TargetId == TargetId) &&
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

    KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);
}

BOOLEAN
YdEventTargetRemovedPending(
    _In_ YD_ADAPTER *Adapter,
    _In_ ULONG TargetId)
{
    BOOLEAN pending;
    KIRQL oldIrql;

    if (TargetId >= YD_MAX_TARGETS) {
        return FALSE;
    }

    KeAcquireSpinLock(&Adapter->AdapterLock, &oldIrql);
    pending = Adapter->EventChannel.TargetRemovedPending[TargetId];
    KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);

    return pending;
}
