#pragma once

#include "..\queue\queue.h"

BOOLEAN
DiskHandleIoControlSrb(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb
);

/* Entry point handed to YumeDiskKMDF through YUMEDISK_CONTROL_ENDPOINT. The
   return value follows the endpoint contract: STATUS_PENDING means the token was
   kept and the KMDF completion routine will run exactly once, anything else
   means the command was settled inline. CompletionContext identifies the
   submission and is handed back with the token; Message is only read during the
   call. */
NTSTATUS
DiskSubmitControlCommand(
    _In_ UINT64 MiniportContext,
    _In_ UINT64 CompletionContext,
    _In_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 Token
);

