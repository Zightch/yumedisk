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
    /* 还有多少条路径持有本请求的指针。分配时计 1（PendingWrites 的队列
       所有权）；每条 DIRECT ACK 在决定锁外拷贝时加 1，每个已占写槽、payload
       还没落地的排水片段也加 1，防止 reset/拆除把这笔完成并释放后，这些
       路径还在用它的指针。每个持有者各自归还自己那一份，最后一次引用归零
       才 DiskFree。 */
    volatile LONG ReferenceCount;
    /* 仍在 PendingWrites 链上。任何摘除路径在 WriteQueueLock 内用
       InterlockedExchange 清掉；直接 ACK 拷贝完成后据此判断该由谁完成
       SRB。reset 摘除和 ACK 结算跨不同的临界区，用 LONG + Interlocked
       避免只靠普通 BOOLEAN 的可见性假设。 */
    volatile LONG Queued;
    /* 本请求尚未结束的 DIRECT ACK 锁外拷贝数。ACK 在 WriteQueueLock 内先
       加计数并多拿一份引用，再在锁外复制，复制结束回同一把锁减计数。请求
       只有在 AckedCount == TotalSeq 且 DirectCopiesPending == 0 时才离开
       PendingWrites：先记账的拷贝结束但还有分片没 ack 时不能完成；最后一片
       到达但前面的拷贝还没结束时，由最后一个结束的拷贝负责摘除。
       计数只在 WriteQueueLock 内增减；请求离开 PendingWrites 后不会再增加，
       只可能被最后一个拷贝减到 0。锁外判断（如 target 结算）用
       InterlockedCompareExchange 读取，保证拿到一个完整快照。 */
    volatile LONG DirectCopiesPending;
    /* 已占写槽、payload 还没落地的排水片段数。排水在 WriteQueueLock 内先
       DrainFragments++ 并多拿一份引用，再在锁外把 SRB 数据写进 WRITE_BATCH
       槽；写完回同一把锁 DrainFragments--。片段在锁外读
       Request->Srb->DataBuffer，而完成 SRB 会把它还给 StorPort，所以请求
       只有在 DirectCopiesPending == 0 且 DrainFragments == 0 时才允许完成；
       任一计数非零时，终止路径只归还队列所有权引用，由最后一个排水片段或
       拷贝结束者完成。计数只在 WriteQueueLock 内增减。 */
    volatile LONG DrainFragments;
    /* 本请求当前是否挂在 Disk->Media.DirectCopyRequests 上（只在
       DirectCopiesPending > 0 时）。由 WriteQueueLock 保护。 */
    BOOLEAN CopyTracked;
    /* 拷贝跟踪链。不能复用 Link：请求在 PendingWrites 和延迟完成链上都要用
       它，而拷贝跟踪可能同时存在。由 WriteQueueLock 保护。 */
    LIST_ENTRY CopyLink;
    /* 入队时所属的 target 实例号。reset 的 DIRECT ACK 屏障按实例过滤，
       target 在 reset 期间被复用时，新实例的拷贝不会进入旧实例的等待。 */
    UINT64 Instance;
    RTL_BITMAP AckedBitmap;
    ULONG AckedBits[1];
} YUME_WRITE_REQUEST, *PYUME_WRITE_REQUEST;

/* 释放一条请求引用；归零时释放内存。完成路径也走这里，所以重复完成只会
   让 Completed 拦住第二次 SRB 完成，引用本身仍各自归还。 */
VOID
DiskReleaseWriteRequest(
    _In_ PYUME_WRITE_REQUEST Request
);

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

VOID
DiskCompleteDeferredWriteCompletions(
    _In_ PVOID DeviceExtension,
    _Inout_ PLIST_ENTRY DeferredWriteCompletions
);
