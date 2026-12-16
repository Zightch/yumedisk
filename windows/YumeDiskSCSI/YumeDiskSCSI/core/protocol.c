/*++
    core/protocol.c - 消息头校验、端点闸门、SRB 地址与 ExData 提取。

    单单元模型：SRB 地址只接受 bus0/target0/lun0；内部消息只接受
    Header.DiskHandle == 0（KMDF 转发时把盘句柄改写成 0）。
--*/

#include "protocol.h"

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

/* Detach 的准入：只拒绝正在停止的适配器；端点已摘时由命令本身幂等成功。 */
NTSTATUS
YdEndpointClosing(
    _Inout_ YD_ADAPTER *Adapter)
{
    KIRQL oldIrql;
    NTSTATUS status = STATUS_SUCCESS;

    KeAcquireSpinLock(&Adapter->SessionLock, &oldIrql);
    if (Adapter->EndpointClosing) {
        status = STATUS_DELETE_PENDING;
    }
    KeReleaseSpinLock(&Adapter->SessionLock, oldIrql);

    return status;
}

BOOLEAN
YdSrbGetAddress(
    _In_ PSTORAGE_REQUEST_BLOCK Srb)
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
    if (btl8->Path != YD_ROOT_PATH_ID ||
        btl8->Target != YD_TARGET_ID ||
        btl8->Lun != YD_ROOT_LUN) {
        return FALSE;
    }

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
