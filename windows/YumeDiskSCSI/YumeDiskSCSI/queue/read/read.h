#pragma once

#include "..\..\core\protocol.h"

/* Ownership signature: an object is only ever settled while it still carries
   its own signature, and only once. Set at allocation, cleared right before the
   object is freed, checked in DiskCompleteReadRequest. */
#define YUME_READ_PARENT_SIGNATURE 0x50526459u /* "YdRP" */
#define YUME_READ_REQUEST_SIGNATURE 0x51526459u /* "YdRQ" */

typedef struct _YUME_READ_PARENT_REQUEST {
    PSTORAGE_REQUEST_BLOCK Srb;
    ULONG TotalDataLength;
    ULONG Signature;
    volatile LONG FinalStatus;
    volatile LONG OutstandingFragmentCount;
    volatile LONG Completed;
} YUME_READ_PARENT_REQUEST, *PYUME_READ_PARENT_REQUEST;

typedef struct _YUME_READ_REQUEST {
    LIST_ENTRY Link;
    PYUME_READ_PARENT_REQUEST Parent;
    UINT64 EventId;
    UINT64 Lba;
    ULONG BlockCount;
    ULONG DataLength;
    ULONG ByteOffset;
    ULONG Signature;
    BOOLEAN SlotIssued;
    volatile LONG Completed;
} YUME_READ_REQUEST, *PYUME_READ_REQUEST;

VOID
DiskCompleteReadRequest(
    _In_ PVOID DeviceExtension,
    _In_ PYUME_READ_REQUEST Request,
    _In_ NTSTATUS Status
);

/* Which call path drains posted slots into pending reads. The count per source
   is exported as ReadPairsAtRegister / ReadPairsAtSrb; their sum is
   ReadSlotsIssued. */
typedef enum _YUME_READ_PAIR_SOURCE {
    YumeReadPairSourceRegister = 0,
    YumeReadPairSourceSrb = 1
} YUME_READ_PAIR_SOURCE;

VOID
DiskDrainReadSlots(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId,
    _In_ YUME_READ_PAIR_SOURCE Source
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

/* Complete every partially filled batch of the target: the app asked for it
   because its batch has not filled within its wait window. */
VOID
DiskFlushReadBatches(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId
);

/* Register path: after a freshly posted batch took every queued read, complete
   that batch now if nothing else is waiting for a slot. */
VOID
DiskCompleteIdleReadBatch(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId,
    _In_ UINT64 BatchId
);
