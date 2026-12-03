#pragma once

#include "..\\..\\..\\core\\protocol.h"

/* Target 的实例与队列状态：复位一个 target 的 pending 状态、切换实例号，
   以及 adapter 初始化和拆除时的队列状态清理。请求完成与事件交付在
   pending.h/pending.c；这里的 DiskFreeQueuedState 额外负责完成 cleanup 时
   仍未摘走的 posted 读/写批 owner（见 pending.h 的职责边界）。 */

VOID
DiskBeginTargetInstance(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId
);

VOID
DiskInitializeQueueState(
    _Out_ PDEVICE_CONTEXT Extension
);

VOID
DiskFreeQueuedState(
    _In_ PVOID DeviceExtension,
    _In_ NTSTATUS Status
);

/* Cleanup 用：ExpectedInstances 非 NULL 时只处理实例号仍匹配的 target。
   DiskHandleRemoveAllDisks 在 deactivate 前给每个 target 取快照，之后如果
   并发 CreateDisk 复用了该 target，旧 sweep 不得摘除或重置新实例的队列。
   NULL 表示不校验实例，供 adapter 卸载路径使用。 */
VOID
DiskFreeQueuedStateForInstances(
    _In_ PVOID DeviceExtension,
    _In_opt_ const UINT64* ExpectedInstances,
    _In_ NTSTATUS Status
);
