#pragma once

#include "write.h"

#include "..\\internal.h"
#include "..\\slot\\slot.h"
#include "..\\..\\core\\memory.h"

/*
 * Write-private helpers shared by the write subcomponents.
 * This header must stay inside queue/write/ and is not a public facade.
 */

/* 请求状态：分配、初始化、查找和结算。 */
PYUME_WRITE_REQUEST
DiskAllocWriteRequest(
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UINT64 Lba,
    _In_ ULONG BlockCount,
    _In_ ULONG DataLength,
    _In_ ULONG SectorSize
);

NTSTATUS
DiskInitializeWriteRequestLocked(
    _Inout_ PYUME_WRITE_REQUEST Request,
    _In_ ULONG PayloadBytes
);

PYUME_WRITE_REQUEST
DiskFindNextWritableRequestLocked(
    _Inout_ PYUME_DISK_QUEUE_STATE Queue
);

PYUME_WRITE_REQUEST
DiskFindWriteRequestByEventIdLocked(
    _In_ const PYUME_DISK_QUEUE_STATE Queue,
    _In_ UINT64 EventId
);

/* 批状态：为一片写挑槽，以及把一副新批挂进投递表。 */
PYUME_WRITE_BATCH
DiskReservePostedWriteBatchLocked(
    _In_ PLIST_ENTRY BatchList,
    _In_ ULONG FragmentBytes,
    _Out_ ULONG* OutSlotIndex
);

NTSTATUS
DiskPostWriteBatch(
    _In_ PVOID DeviceExtension,
    _In_ const YUME_SLOT_OWNER* Owner,
    _In_ PYUMEDISK_WRITE_BATCH Request,
    _In_ UCHAR TargetId,
    _In_ UINT64 TxId
);

/* ACK 结算：锁内记账，锁外直拷，最后统一完成延迟链上的请求。 */
VOID
DiskSettleWriteAckList(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ PYUME_DISK Disk,
    _In_ const YUMEDISK_WRITE_ACK_RANGE* Ranges,
    _In_ ULONG RangeCount,
    _Inout_ PYUMEDISK_WRITE_BATCH_RESULT Result
);
