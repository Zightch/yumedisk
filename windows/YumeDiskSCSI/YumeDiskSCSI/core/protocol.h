#pragma once

#include "defs.h"

NTSTATUS YdValidateHeader(
    _In_reads_bytes_(Length) PYUMEDISK_MESSAGE Message,
    _In_ ULONG Length,
    _Out_ PULONG PayloadLength);

NTSTATUS YdEndpointReady(_Inout_ YD_ADAPTER *Adapter);
/* 只检查适配器是否正在停止：Detach 在端点已摘时仍然幂等成功。 */
NTSTATUS YdEndpointClosing(_Inout_ YD_ADAPTER *Adapter);

BOOLEAN YdSrbGetAddress(_In_ PSTORAGE_REQUEST_BLOCK Srb);
PVOID YdSrbGetScsiExData(_In_ PSTORAGE_REQUEST_BLOCK Srb, _In_ SRBEXDATATYPE Type);
BOOLEAN YdSrbGetPnpAction(
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _Out_ STOR_PNP_ACTION *Action,
    _Out_ PULONG Flags);
