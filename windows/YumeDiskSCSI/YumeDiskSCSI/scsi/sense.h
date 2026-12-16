#pragma once

#include "../core/defs.h"

VOID YdSrbSetStatus(_Inout_ PSTORAGE_REQUEST_BLOCK Srb, _In_ NTSTATUS Status);
VOID YdSrbFailSense(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UCHAR SrbStatus,
    _In_ UCHAR SenseKey,
    _In_ UCHAR Asc,
    _In_ UCHAR Ascq);
VOID YdSrbNotifyComplete(_Inout_ YD_ADAPTER *Adapter, _Inout_ PSTORAGE_REQUEST_BLOCK Srb);
VOID YdSrbComplete(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ NTSTATUS Status);
