#pragma once

#include "..\\..\\..\\core\\protocol.h"

/* Target 的实例与队列状态：复位一个 target 的 pending 状态、切换实例号，
   以及 adapter 初始化和拆除时的队列状态清理。请求完成与事件交付在
   pending.h/pending.c，这里只改状态、不完成任何 SRB。 */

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
    _In_ PVOID DeviceExtension
);
