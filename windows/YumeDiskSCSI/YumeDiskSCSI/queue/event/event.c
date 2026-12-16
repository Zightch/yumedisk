/*++
    queue/event/event.c - 每 adapter 事件通道。

    单单元模型：miniport 只产生 StopRequest（安全弹出）；DeviceRemoved 由
    KMDF 生成。记录里的 DiskHandle 一律写 0，KMDF 交付应用前改写为盘句柄。

    一个挂起提交 + 一个定长记录队列；有提交时交付队头并完成它，没有提交时
    留在队列里。全部状态由 Adapter->EventLock 保护，完成回调在锁外调用。
--*/

#include "../../core/protocol.h"
#include "event.h"

/* This miniport emits only StopRequest. Keep the attempt number until a
   buffer is available. KMDF supplies the application disk handle. */
static VOID
YdEventWriteStop(_Out_ PYUMEDISK_DISK_EVENT Output, _In_ ULONG Attempt)
{
    Output->EventKind = (ULONG)YumeDiskDiskEventStopRequest;
    Output->Flags = Attempt;
    Output->Status = STATUS_SUCCESS;
    Output->DiskHandle = YD_TARGET_ID;
}

VOID
YdEventPostStopRequest(_Inout_ YD_ADAPTER *Adapter, _In_ ULONG Attempt)
{
    YD_EVENT_CHANNEL *channel = &Adapter->EventChannel;
    YD_COMPLETION done = {0};
    KIRQL oldIrql;

    KeAcquireSpinLock(&Adapter->EventLock, &oldIrql);
    if (channel->Closed) {
        KeReleaseSpinLock(&Adapter->EventLock, oldIrql);
        return;
    }
    if (channel->Completion.Routine != NULL) {
        NT_ASSERT(channel->Count == 0);
        YdEventWriteStop(channel->Output, Attempt);
        channel->Output = NULL;
        done = YdTakeCompletion(&channel->Completion);
    } else if (channel->Count < YD_EVENT_RECORD_MAX) {
        ULONG index = (channel->Head + channel->Count) % YD_EVENT_RECORD_MAX;
        channel->Attempts[index] = Attempt;
        channel->Count++;
    } else {
        channel->Faulted = TRUE;
    }
    KeReleaseSpinLock(&Adapter->EventLock, oldIrql);
    YdComplete(done, STATUS_SUCCESS);
}

NTSTATUS
YdEventSubmitSlot(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ YD_COMPLETION Completion)
{
    PYUMEDISK_SUBMIT_EVENT_SLOT request;
    PYUMEDISK_EVENT_SLOT_DESCRIPTOR slot;
    YD_EVENT_CHANNEL *channel;
    NTSTATUS status;
    ULONG payloadLength = 0;
    KIRQL oldIrql;
    PYUMEDISK_DISK_EVENT output;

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

    if (channel->Completion.Routine != NULL) {
        KeReleaseSpinLock(&Adapter->EventLock, oldIrql);
        return STATUS_DEVICE_BUSY;
    }

    if (channel->Faulted) {
        channel->Faulted = FALSE;
        KeReleaseSpinLock(&Adapter->EventLock, oldIrql);
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    output = (PYUMEDISK_DISK_EVENT)(ULONG_PTR)slot->KernelVa;
    if (channel->Count != 0) {
        /* A synchronous result never publishes the callback. */
        YdEventWriteStop(output, channel->Attempts[channel->Head]);
        channel->Head = (channel->Head + 1) % YD_EVENT_RECORD_MAX;
        channel->Count--;
        status = STATUS_SUCCESS;
    } else {
        channel->Output = output;
        channel->Completion = Completion;
        status = STATUS_PENDING;
    }
    KeReleaseSpinLock(&Adapter->EventLock, oldIrql);
    return status;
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
    YD_COMPLETION done;
    KIRQL oldIrql;

    KeAcquireSpinLock(&Adapter->EventLock, &oldIrql);
    done = YdTakeCompletion(&channel->Completion);
    channel->Output = NULL;
    channel->Head = 0;
    channel->Count = 0;
    channel->Faulted = FALSE;
    channel->Closed = TRUE;
    KeReleaseSpinLock(&Adapter->EventLock, oldIrql);
    YdComplete(done, Status);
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
        if (channel->Attempts[pos] == Attempt) {
            ULONG move;

            for (move = index; (move + 1) < channel->Count; move++) {
                ULONG from = (channel->Head + move + 1) % YD_EVENT_RECORD_MAX;
                ULONG to = (channel->Head + move) % YD_EVENT_RECORD_MAX;

                channel->Attempts[to] = channel->Attempts[from];
            }
            channel->Count--;
            break;
        }
    }

    KeReleaseSpinLock(&Adapter->EventLock, oldIrql);
}
