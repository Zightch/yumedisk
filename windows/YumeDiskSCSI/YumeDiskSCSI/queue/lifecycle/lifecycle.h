#pragma once

#include "..\\..\\core\\protocol.h"

VOID
DiskInitializeQueueState(
    _Out_ PDEVICE_CONTEXT Extension
);

/* 复用 target：递增实例号并在 InstanceLock 内清空队列状态、事件 latch 和
   弹出等待。旧的异步结算看到实例号已变，不会落到新盘上。 */
VOID
DiskBeginTargetInstance(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId
);

VOID
DiskInitializeFlushWorker(
    _In_ PDEVICE_CONTEXT Extension
);

VOID
DiskShutdownFlushWorker(
    _In_ PDEVICE_CONTEXT Extension
);

BOOLEAN
DiskQueueFlushSrb(
    _In_ PVOID DeviceExtension,
    _In_ PVOID Srb,
    _In_ ULONG TargetId
);

/* START STOP UNIT(LoEj=1) 的 SRB：排空在途写 → 交付 StopPending →
   等 AdoptStagingAck（上限 3 秒）→ 按结果完成。 */
BOOLEAN
DiskQueueAdoptEjectSrb(
    _In_ PVOID DeviceExtension,
    _In_ PVOID Srb,
    _In_ ULONG TargetId
);

VOID
DiskFreeQueuedState(
    _In_ PVOID DeviceExtension
);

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
