#pragma once

#include "..\..\core\protocol.h"

/* Ownership signature: see the matching comment in queue\read\read.h. */
#define YUME_WRITE_REQUEST_SIGNATURE 0x57526459u /* "YdRW" */

typedef struct _YUME_WRITE_REQUEST {
    LIST_ENTRY Link;
    PSTORAGE_REQUEST_BLOCK Srb;
    UINT64 EventId;
    UINT64 BaseLba;
    ULONG BlockCount;
    ULONG TotalBytes;
    ULONG MaxSeq;
    ULONG TotalSeq;
    ULONG PayloadBytes;
    ULONG NextIssueSeq;
    ULONG AckedCount;
    ULONG Signature;
    NTSTATUS FinalStatus;
    volatile LONG Completed;
    RTL_BITMAP AckedBitmap;
    ULONG AckedBits[1];
} YUME_WRITE_REQUEST, *PYUME_WRITE_REQUEST;

VOID
DiskCompleteWriteRequest(
    _In_ PVOID DeviceExtension,
    _In_ PYUME_WRITE_REQUEST Request
);

VOID
DiskDrainWriteSlots(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId
);

/* Batch ownership helpers shared by the drain, the flush, cancel and teardown
   paths. The complete call runs outside the queue lock, because the owner
   completion calls into the KMDF at DISPATCH_LEVEL. */
PYUME_WRITE_BATCH
DiskFindWriteBatchByIdLocked(
    _In_ const LIST_ENTRY* BatchList,
    _In_ UINT64 BatchId
);

VOID
DiskCompleteWriteBatch(
    _In_ PVOID DeviceExtension,
    _Inout_ PYUME_WRITE_BATCH Batch,
    _In_ ULONG FilledCount,
    _In_ ULONG PendingWriteCount,
    _In_ NTSTATUS Status
);

NTSTATUS
DiskHandleWriteBatchIoctl(
    _In_ PVOID DeviceExtension,
    _In_ const YUME_SLOT_OWNER* Owner,
    _Inout_ PYUMEDISK_MESSAGE Message
);

VOID
DiskFlushWriteBatches(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId
);

NTSTATUS
DiskQueueWriteSrb(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UCHAR TargetId,
    _In_ UINT64 Lba,
    _In_ ULONG BlockCount,
    _In_ ULONG DataLength
);

NTSTATUS
DiskHandleWriteAckBatchIoctl(
    _In_ PVOID DeviceExtension,
    _Inout_ PYUMEDISK_MESSAGE Message,
    _Inout_ PLIST_ENTRY DeferredWriteCompletions
);

VOID
DiskCompleteDeferredWriteCompletions(
    _In_ PVOID DeviceExtension,
    _Inout_ PLIST_ENTRY DeferredWriteCompletions
);
