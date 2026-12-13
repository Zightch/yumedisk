/*++
    control/endpoint.c - 直连 SubmitRoutine。

    KMDF 在 AttachControl 后直接调用这里，稳定态不进入 Storport。
    返回 STATUS_PENDING 表示 token 被持有、以后恰好回调一次；其它返回值
    表示当场完成，不再回调。
--*/

#include "../core/defs.h"

NTSTATUS
YdCancelSlotSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ UINT64 CompletionRoutine)
{
    const YUMEDISK_CANCEL_SLOT *cancel;
    ULONG payloadLength = 0;
    NTSTATUS status;
    BOOLEAN found;

    UNREFERENCED_PARAMETER(CompletionContext);
    UNREFERENCED_PARAMETER(Token);
    UNREFERENCED_PARAMETER(CompletionRoutine);

    status = YdValidateHeader(Message, MessageSize, &payloadLength);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if ((payloadLength != sizeof(YUMEDISK_CANCEL_SLOT)) ||
        (Message->Header.DiskHandle != YD_TARGET_ID)) {
        return STATUS_INVALID_PARAMETER;
    }

    cancel = (const YUMEDISK_CANCEL_SLOT *)Message->Payload;

    /* Header.DiskHandle 由 KMDF 改写为 0；载荷里的 DiskHandle 是应用看到的
       会话盘 id，miniport 不解释它，只按本地单元取消。 */
    if ((cancel->SlotId == 0) ||
        ((cancel->SlotType != (UINT32)YumeDiskSlotTypeRead) &&
         (cancel->SlotType != (UINT32)YumeDiskSlotTypeWrite))) {
        return STATUS_INVALID_PARAMETER;
    }

    if (cancel->SlotType == (UINT32)YumeDiskSlotTypeRead) {
        found = YdReadCancelBatch(&Adapter->Unit, cancel->SlotId, STATUS_CANCELLED);
    } else {
        found = YdWriteCancelBatch(&Adapter->Unit, cancel->SlotId, STATUS_CANCELLED);
    }

    return found ? STATUS_SUCCESS : STATUS_NOT_FOUND;
}

LONG
YdControlSubmit(
    _In_ UINT64 MiniportContext,
    _In_ UINT64 CompletionContext,
    _In_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 Token)
{
    YD_ADAPTER *adapter = (YD_ADAPTER *)(ULONG_PTR)MiniportContext;
    NTSTATUS status;
    NTSTATUS sessionStatus;
    UINT64 routine = 0;
    ULONG payloadLength = 0;

    if ((adapter == NULL) || (Message == NULL) || (Token == 0)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (MessageSize < YD_MESSAGE_BASE) {
        return STATUS_INVALID_PARAMETER;
    }

    status = YdEndpointReady(adapter);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (!YdEndpointGetRoutine(adapter, &routine)) {
        return STATUS_DEVICE_NOT_READY;
    }

    sessionStatus = YdSessionCheck(adapter, Message->Header.SessionId);
    if (!NT_SUCCESS(sessionStatus)) {
        return sessionStatus;
    }

    switch (Message->Header.Command) {
    case YumeDiskCommandSubmitEventSlot:
        status = YdEventSubmitSlot(adapter, Message, MessageSize,
                                   CompletionContext, Token, routine);
        break;

    case YumeDiskCommandReadBatch:
        status = YdReadBatchSubmit(adapter, Message, MessageSize,
                                   CompletionContext, Token, routine);
        break;

    case YumeDiskCommandWriteBatch:
        status = YdWriteBatchSubmit(adapter, Message, MessageSize,
                                    CompletionContext, Token, routine);
        break;

    case YumeDiskCommandWatchUnitStop:
        status = YdUnitWatchSubmit(adapter, Message, MessageSize,
                                   CompletionContext, Token, routine);
        break;

    case YumeDiskCommandCancelSlot:
        status = YdCancelSlotSubmit(adapter, Message, MessageSize,
                                    CompletionContext, Token, routine);
        break;

    case YumeDiskCommandRemoveUnit:
        /*
         * 关闭时 StorPort 队列可能仍被待处理的系统 SRB 占住，停单元
         * 命令不能排在它要清理的队列后面。这条直连调用同步执行
         * YdUnitTearDown：sweep 读/写队列、以 CANCELLED 完成系统 SRB
         * 和槽 owner，不持有 completion token。
         */
        status = YdValidateHeader(Message, MessageSize, &payloadLength);
        if (NT_SUCCESS(status)) {
            status = YdUnitRemove(adapter, Message, payloadLength);
        }
        break;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    return status;
}
