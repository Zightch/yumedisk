#pragma once

#include "../../core/defs.h"

BOOLEAN YdReadQueue(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG64 Lba);
NTSTATUS YdReadBatchSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ YD_COMPLETION Completion);

BOOLEAN YdReadCancelBatch(_Inout_ YD_UNIT *Unit, _In_ ULONG64 BatchId, _In_ NTSTATUS Status);
VOID YdReadFillLocked(_Inout_ YD_UNIT *Unit, _Inout_ PLIST_ENTRY Completed);
/* 锁内：job 进入 DoneJobs 时递减 Reads；之后不会再有数据面工作碰这个 job。 */
VOID YdReadJobDoneLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_READ_JOB *Job,
    _In_ NTSTATUS Status,
    _Inout_ PLIST_ENTRY DoneJobs);
VOID YdReadSweepLocked(
    _Inout_ YD_UNIT *Unit,
    _In_ NTSTATUS Status,
    _Inout_ PLIST_ENTRY DoneBatches,
    _Inout_ PLIST_ENTRY DoneJobs);
VOID YdReadRetireBatchLocked(
    _Inout_ YD_READ_BATCH *Batch,
    _Inout_ PLIST_ENTRY Completed,
    _In_ NTSTATUS Status,
    _In_ BOOLEAN Idle,
    _In_ ULONG Pending);
VOID YdReadCompleteRetired(_Inout_ PLIST_ENTRY Completed);
VOID YdReadCompleteJobs(_Inout_ PLIST_ENTRY Completed);
