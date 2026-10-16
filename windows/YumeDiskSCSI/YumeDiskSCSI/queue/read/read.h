#pragma once

#include "..\..\core\protocol.h"

typedef struct _YUME_READ_PARENT_REQUEST {
    PSTORAGE_REQUEST_BLOCK Srb;
    ULONG TotalDataLength;
    volatile LONG FinalStatus;
    volatile LONG OutstandingFragmentCount;
} YUME_READ_PARENT_REQUEST, *PYUME_READ_PARENT_REQUEST;

typedef struct _YUME_READ_REQUEST {
    LIST_ENTRY Link;
    PYUME_READ_PARENT_REQUEST Parent;
    UINT64 EventId;
    UINT64 Lba;
    ULONG BlockCount;
    ULONG DataLength;
    ULONG ByteOffset;
    BOOLEAN SlotIssued;
} YUME_READ_REQUEST, *PYUME_READ_REQUEST;

VOID
DiskCompleteReadRequest(
    _In_ PVOID DeviceExtension,
    _In_ PYUME_READ_REQUEST Request,
    _In_ NTSTATUS Status
);

VOID
DiskDrainReadSlots(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId
);

NTSTATUS
DiskQueueReadSrb(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UCHAR TargetId,
    _In_ UINT64 Lba,
    _In_ ULONG BlockCount,
    _In_ ULONG DataLength
);

NTSTATUS
DiskApplyReadAck(
    _In_ PVOID DeviceExtension,
    _In_ UINT32 TargetId,
    _In_ UINT64 EventId,
    _In_ NTSTATUS IoStatus,
    _In_ ULONG DataLength,
    _In_ UINT64 KernelVa
);

NTSTATUS
DiskHandleReadAckIoctl(
    _In_ PVOID DeviceExtension,
    _Inout_ PYUMEDISK_MESSAGE Message
);
