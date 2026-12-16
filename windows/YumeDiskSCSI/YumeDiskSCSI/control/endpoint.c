/*++
    control/endpoint.c - 直连 SubmitRoutine 入口。

    端点在子适配器启动上报（YUMEDISK_ADAPTER_STATE）里交给 KMDF。所有
    KMDF → SCSI 命令都从这里进入：数据面槽命令、同步控制命令、RemoveUnit
    与 DetachControl。返回 STATUS_PENDING 表示 token 被持有、以后恰好回调
    一次；其它返回值表示当场完成，不再回调。

    EndpointClosing 由 YdAdapterStop 第一步置位；置位之后所有直连入口返回
    DELETE_PENDING，直到适配器停止完成。
--*/

#include "../core/protocol.h"
#include "../queue/event/event.h"
#include "../queue/read/read.h"
#include "../queue/write/write.h"
#include "../unit/unit.h"
#include "control.h"

static NTSTATUS
YdCancelSlotSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize)
{
    const YUMEDISK_CANCEL_SLOT *cancel;
    ULONG payloadLength = 0;
    NTSTATUS status;
    BOOLEAN found;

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
        found = YdWriteCancelBatch(&Adapter->Unit, cancel->SlotId);
    }

    return found ? STATUS_SUCCESS : STATUS_NOT_FOUND;
}

LONG
YdControlSubmit(
    _In_ UINT64 MiniportContext,
    _In_ UINT64 CompletionContext,
    _In_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 Token,
    _In_ UINT64 CompletionRoutine)
{
    YD_ADAPTER *adapter = (YD_ADAPTER *)(ULONG_PTR)MiniportContext;
    YD_COMPLETION completion;
    NTSTATUS status;

    if ((adapter == NULL) || (Message == NULL) || (Token == 0)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (MessageSize < YD_MESSAGE_BASE) {
        return STATUS_INVALID_PARAMETER;
    }

    /* R8-G4-02：会话命令的 SessionId 必须非零；没有 Attach 握手兜底。 */
    if (Message->Header.SessionId == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    /*
     * Detach 是唯一允许在端点已摘之后到达的命令：重复 Detach 幂等成功。
     * 它只拒绝正在停止的适配器；此时事件通道由适配器停止收尾。
     */
    if (Message->Header.Command == YumeDiskCommandDetachControl) {
        status = YdEndpointClosing(adapter);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        return YdDetachControl(adapter, Message, MessageSize);
    }

    status = YdEndpointReady(adapter);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Synchronous commands never retain a completion, even when cancellation
       completes another request inline. Remove runs outside the SRB queue. */
    switch (Message->Header.Command) {
    case YumeDiskCommandCancelSlot:
        return YdCancelSlotSubmit(adapter, Message, MessageSize);
    case YumeDiskCommandConfigureUnit:
        return YdConfigureUnit(adapter, Message, MessageSize);
    case YumeDiskCommandRemoveUnit:
        return YdUnitRemove(adapter, Message, MessageSize);
    case YumeDiskCommandStopResponse:
        return YdStopResponse(adapter, Message, MessageSize);
    case YumeDiskCommandNotifyDataChanged:
        return YdNotifyDataChanged(adapter, Message, MessageSize);
    default:
        break;
    }

    completion.Routine = (PYUMEDISK_CONTROL_COMPLETE_ROUTINE)(ULONG_PTR)CompletionRoutine;
    completion.Context = CompletionContext;
    completion.Token = Token;
    switch (Message->Header.Command) {
    case YumeDiskCommandSubmitEventSlot:
        return completion.Routine != NULL
            ? YdEventSubmitSlot(adapter, Message, MessageSize, completion) : STATUS_INVALID_PARAMETER;
    case YumeDiskCommandReadBatch:
        return completion.Routine != NULL
            ? YdReadBatchSubmit(adapter, Message, MessageSize, completion) : STATUS_INVALID_PARAMETER;
    case YumeDiskCommandWriteBatch:
        return completion.Routine != NULL
            ? YdWriteBatchSubmit(adapter, Message, MessageSize, completion) : STATUS_INVALID_PARAMETER;
    case YumeDiskCommandWatchUnitStop:
        return completion.Routine != NULL
            ? YdUnitWatchSubmit(adapter, Message, MessageSize, completion) : STATUS_INVALID_PARAMETER;
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}
