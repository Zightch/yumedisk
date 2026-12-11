/*++
    core/protocol.c - 公共消息头、会话闸门、SRB 地址与 ExData 提取。

    校验顺序照 2026-12-07-driver-protocol-contract.md §4.2：
      1. 长度 >= 头大小；2. PayloadLength 不溢出；3. Size 覆盖头 + payload；
      4. 命令不在分发表里由调用方拒绝。
--*/

#include "defs.h"

NTSTATUS
YdValidateHeader(
    _In_reads_bytes_(Length) PYUMEDISK_MESSAGE Message,
    _In_ ULONG Length,
    _Out_ PULONG PayloadLength)
{
    PYUMEDISK_HEADER header = &Message->Header;
    ULONG payload;

    *PayloadLength = 0;

    if (Length < YD_MESSAGE_BASE) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    payload = header->PayloadLength;
    if (payload > MAXULONG - YD_MESSAGE_BASE) {
        return STATUS_INVALID_PARAMETER;
    }

    if (header->Size < YD_MESSAGE_BASE) {
        return STATUS_INVALID_PARAMETER;
    }
    if (header->Size > Length) {
        return STATUS_INVALID_PARAMETER;
    }
    if (header->Size < YD_MESSAGE_BASE + payload) {
        return STATUS_INVALID_PARAMETER;
    }

    *PayloadLength = payload;
    return STATUS_SUCCESS;
}

NTSTATUS
YdSessionCheck(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG64 SessionId)
{
    KIRQL oldIrql;
    NTSTATUS status;

    KeAcquireSpinLock(&Adapter->SessionLock, &oldIrql);

    if (Adapter->CurrentSessionId == 0) {
        status = STATUS_DEVICE_NOT_READY;
    } else if (SessionId == 0) {
        status = STATUS_INVALID_PARAMETER;
    } else if (SessionId != Adapter->CurrentSessionId) {
        status = STATUS_SHARING_VIOLATION;
    } else {
        status = STATUS_SUCCESS;
    }

    KeReleaseSpinLock(&Adapter->SessionLock, oldIrql);
    return status;
}

VOID
YdSessionClaim(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG64 SessionId)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Adapter->SessionLock, &oldIrql);
    Adapter->CurrentSessionId = SessionId;
    KeReleaseSpinLock(&Adapter->SessionLock, oldIrql);
}

/* 控制器执行生命周期作业时的复查：作业带的会话号必须仍是当前会话。
   不返回具体错误，调用方统一按 STATUS_DELETE_PENDING 失败。 */
BOOLEAN
YdSessionIsCurrent(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG64 SessionId)
{
    KIRQL oldIrql;
    BOOLEAN current;

    KeAcquireSpinLock(&Adapter->SessionLock, &oldIrql);
    current = (SessionId != 0) && (SessionId == Adapter->CurrentSessionId);
    KeReleaseSpinLock(&Adapter->SessionLock, oldIrql);

    return current;
}

VOID
YdSessionBeginClose(
    _Inout_ YD_ADAPTER *Adapter)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Adapter->SessionLock, &oldIrql);
    Adapter->EndpointClosing = TRUE;
    Adapter->CompletionRoutine = 0;
    Adapter->CurrentSessionId = 0;
    /* 不清 NextEventId：见 AttachControl 的说明，编号在 adapter 生命周期内单调。 */
    KeReleaseSpinLock(&Adapter->SessionLock, oldIrql);

    /* 会话级事件通道：无条件以 STATUS_CANCELLED 完成挂起提交、丢弃未交付记录、
       清 TargetRemovedPending，并置 Closed 阻止关闭后的记录漏进下一次会话。
       两把锁不嵌套：会话状态已经写完才进通道。 */
    YdEventCloseChannel(Adapter, STATUS_CANCELLED);
}

/* 关闭闸门：控制端点关闭后只有 Attach/Detach/QueryScsiInfo/RemoveAllDisks 进入。 */
NTSTATUS
YdEndpointCheck(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ BOOLEAN ClosingCommand)
{
    KIRQL oldIrql;
    NTSTATUS status = STATUS_SUCCESS;

    KeAcquireSpinLock(&Adapter->SessionLock, &oldIrql);
    if (Adapter->EndpointClosing && !ClosingCommand) {
        status = STATUS_DELETE_PENDING;
    }
    KeReleaseSpinLock(&Adapter->SessionLock, oldIrql);

    return status;
}

/* 直连端点提交前的准入：关闭中返回 DELETE_PENDING，未注册返回 DEVICE_NOT_READY。 */
NTSTATUS
YdEndpointReady(
    _Inout_ YD_ADAPTER *Adapter)
{
    KIRQL oldIrql;
    NTSTATUS status = STATUS_SUCCESS;

    KeAcquireSpinLock(&Adapter->SessionLock, &oldIrql);
    if (Adapter->EndpointClosing) {
        status = STATUS_DELETE_PENDING;
    } else if (!Adapter->EndpointAttached) {
        status = STATUS_DEVICE_NOT_READY;
    }
    KeReleaseSpinLock(&Adapter->SessionLock, oldIrql);

    return status;
}

BOOLEAN
YdEndpointGetRoutine(
    _Inout_ YD_ADAPTER *Adapter,
    _Out_ UINT64 *Routine)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Adapter->SessionLock, &oldIrql);
    *Routine = Adapter->CompletionRoutine;
    KeReleaseSpinLock(&Adapter->SessionLock, oldIrql);

    return (*Routine != 0);
}

BOOLEAN
YdSrbGetAddress(
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _Out_ PULONG TargetId)
{
    PSTOR_ADDRESS address;
    PSTOR_ADDR_BTL8 btl8;

    if (Srb->Function != SRB_FUNCTION_STORAGE_REQUEST_BLOCK) {
        return FALSE;
    }
    if (Srb->AddressOffset == 0 || Srb->AddressOffset >= Srb->SrbLength) {
        return FALSE;
    }
    if (Srb->AddressOffset + sizeof(STOR_ADDRESS) > Srb->SrbLength) {
        return FALSE;
    }

    address = (PSTOR_ADDRESS)((PUCHAR)Srb + Srb->AddressOffset);
    if (address->Type != STOR_ADDRESS_TYPE_BTL8) {
        return FALSE;
    }
    if (address->AddressLength != STOR_ADDR_BTL8_ADDRESS_LENGTH) {
        return FALSE;
    }
    if (Srb->AddressOffset + sizeof(STOR_ADDR_BTL8) > Srb->SrbLength) {
        return FALSE;
    }

    btl8 = (PSTOR_ADDR_BTL8)address;
    if (btl8->Path != YD_ROOT_PATH_ID || btl8->Lun != YD_ROOT_LUN) {
        return FALSE;
    }
    if (btl8->Target > YD_MAX_USABLE_TARGET) {
        return FALSE;
    }

    *TargetId = btl8->Target;
    return TRUE;
}

PVOID
YdSrbGetScsiExData(
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ SRBEXDATATYPE Type)
{
    PSRBEX_DATA exData;
    ULONG offset;

    if (Srb->Function != SRB_FUNCTION_STORAGE_REQUEST_BLOCK) {
        return NULL;
    }
    if (Srb->NumSrbExData != 1) {
        return NULL;
    }

    offset = Srb->SrbExDataOffset[0];
    if (offset == 0 || offset < sizeof(STORAGE_REQUEST_BLOCK) || offset >= Srb->SrbLength) {
        return NULL;
    }
    if (offset + sizeof(SRBEX_DATA) > Srb->SrbLength) {
        return NULL;
    }

    exData = (PSRBEX_DATA)((PUCHAR)Srb + offset);
    if (exData->Type != Type) {
        return NULL;
    }

    return exData;
}

/* PnP 请求的 action：不需要 target 地址。 */
BOOLEAN
YdSrbGetPnpAction(
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _Out_ STOR_PNP_ACTION *Action,
    _Out_ PULONG Flags)
{
    PSRBEX_DATA_PNP pnp = (PSRBEX_DATA_PNP)YdSrbGetScsiExData(Srb, SrbExDataTypePnP);

    if (pnp == NULL) {
        return FALSE;
    }
    if (pnp->Length < SRBEX_DATA_PNP_LENGTH) {
        return FALSE;
    }

    *Action = pnp->PnPAction;
    *Flags = pnp->SrbPnPFlags;
    return TRUE;
}
