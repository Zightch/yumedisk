#pragma once

#include "..\\..\\..\\core\\protocol.h"

/* Target 的 pending 结算：把该实例的读/写请求、批和事件槽按给定状态完成。
   实例号检查与列表摘除在同一把 InstanceLock 内完成，旧实例的迟到结算不会
   摘到新实例的请求。 */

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
