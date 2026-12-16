#pragma once

#include "../../core/defs.h"

NTSTATUS YdEventSubmitSlot(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ YD_COMPLETION Completion);
VOID YdEventInitChannel(_Inout_ YD_ADAPTER *Adapter);
VOID YdEventCloseChannel(_Inout_ YD_ADAPTER *Adapter, _In_ NTSTATUS Status);
VOID YdEventPostStopRequest(_Inout_ YD_ADAPTER *Adapter, _In_ ULONG Attempt);
VOID YdEventWithdrawStopRequest(_Inout_ YD_ADAPTER *Adapter, _In_ ULONG Attempt);
