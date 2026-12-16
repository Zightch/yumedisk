#pragma once

#include "../../core/defs.h"

BOOLEAN YdWriteQueue(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG64 Lba);
VOID YdWriteDrain(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PLIST_ENTRY DoneBatches,
    _Inout_ PLIST_ENTRY DoneJobs);
VOID YdWriteSweepLocked(
    _Inout_ YD_UNIT *Unit,
    _In_ NTSTATUS Status,
    _Inout_ PLIST_ENTRY DoneBatches,
    _Inout_ PLIST_ENTRY DoneJobs);
VOID YdWriteMaybeCompleteLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_WRITE_JOB *Job,
    _Inout_ PLIST_ENTRY DoneJobs);
VOID YdWriteCompleteJobs(_Inout_ PLIST_ENTRY Done);

/* 写事件终态：把已完成的确认项填进结果并同时摘链。驱动是写事件终态的唯一
   权威，Status 由驱动按分片 ack 与 SRB 结果给出。调用方持有 Unit->Lock。
   Fill 每次都会写 ClosedCount（没有就写 0）。 */
VOID YdWriteCloseFillLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PYUMEDISK_WRITE_BATCH_RESULT Result);
/* 拆除：释放所有还没交付的确认项，宿主靠移除/关闭收尾。调用方持有
   Unit->Lock。 */
VOID YdWriteCloseSweepLocked(_Inout_ YD_UNIT *Unit);

NTSTATUS YdWriteBatchSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ YD_COMPLETION Completion);

NTSTATUS YdWriteSettleAck(
    _Inout_ YD_UNIT *Unit,
    _In_ const YUMEDISK_WRITE_ACK_RANGE *Ack,
    _Inout_ PLIST_ENTRY DoneJobs);

BOOLEAN YdWriteCancelBatch(_Inout_ YD_UNIT *Unit, _In_ ULONG64 BatchId);
VOID YdWriteCheckRetireBatchLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_WRITE_BATCH *Batch,
    _Inout_ PLIST_ENTRY DoneBatches);
VOID YdWriteCompleteBatches(_Inout_ PLIST_ENTRY Done);
