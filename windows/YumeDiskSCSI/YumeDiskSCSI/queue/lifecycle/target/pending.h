#pragma once

#include "..\\..\\..\\core\\protocol.h"

/* Target 的 pending 结算：把该实例的读/写请求、批和事件槽按给定状态完成。
   实例号检查与列表摘除在同一把 InstanceLock 内完成，旧实例的迟到结算不会
   摘到新实例的请求。

   pending SRB 的完成归属：
   - DirectCopiesPending / DrainFragments 都为 0 时，队列所有权引用直接
     完成 SRB；
   - 任一计数非零时只归还队列所有权引用，由最后一个 DIRECT ACK 拷贝或
     排水片段按这里写好的 FinalStatus 完成。

   cleanup 的职责边界：
   - DiskCompleteAllPending 只完成 PendingReads / PendingWrites 里的 SRB 和
     挂起的 event slot；
   - posted 读/写批由 DiskFreeQueuedState 在重置状态前用
     DiskDetachPostedBatchesLocked 摘除，再由 DiskCompleteDetachedPostedBatches
     在锁外完成。两边都在队列锁内摘链，谁摘到谁完成，不重复。 */

VOID
DiskCompleteTargetPending(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 ExpectedInstance,
    _In_ NTSTATUS Status
);

VOID
DiskCompleteTargetPendingWithEvent(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 ExpectedInstance,
    _In_ NTSTATUS IoStatus,
    _In_ const YUMEDISK_DISK_EVENT* EventRecord
);

VOID
DiskCompleteAllPending(
    _In_ PVOID DeviceExtension,
    _In_ NTSTATUS Status
);

/* 调用者持有 Disk->InstanceLock 且本地链表已初始化。只摘链、不完成 owner。
   InFlight != 0 的写批留在排水线程手里，置 CancelRequested 后由它按
   STATUS_CANCELLED 完成；其余批摘到 ReadBatches / WriteBatches。 */
VOID
DiskDetachPostedBatchesLocked(
    _Inout_ PYUME_DISK Disk,
    _Inout_ PLIST_ENTRY ReadBatches,
    _Inout_ PLIST_ENTRY WriteBatches
);

/* 完成 DiskDetachPostedBatchesLocked 摘出的批。调用者不得持有任何锁。 */
VOID
DiskCompleteDetachedPostedBatches(
    _In_ PVOID DeviceExtension,
    _Inout_ PLIST_ENTRY ReadBatches,
    _Inout_ PLIST_ENTRY WriteBatches,
    _In_ NTSTATUS Status
);
