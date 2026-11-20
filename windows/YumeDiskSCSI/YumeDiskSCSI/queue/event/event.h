#pragma once

#include "..\\..\\core\\protocol.h"

BOOLEAN
DiskCompletePendingEventSlot(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 ExpectedInstance,
    _In_ NTSTATUS Status,
    _In_opt_ const YUMEDISK_DISK_EVENT* EventRecord
);

/* 交付事件；没有挂起 slot 时先记下，等下一次 SubmitEventSlot 立即交付。
   ExpectedInstance 不是当前实例时直接丢弃。EventFlags 对 StopPending 是
   本次接管的 attempt，写入事件的 Flags；TargetRemoved 传 0。 */
VOID
DiskDeliverEventOrLatch(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 ExpectedInstance,
    _In_ ULONG EventKind,
    _In_ LONG EventStatus,
    _In_ UINT32 EventFlags
);

/* 弹出失败时撤掉还没交付的 StopPending：事件已经交给应用的不受影响，
   但不能在下一次 SubmitEventSlot 时补发一条过期的接管请求。只撤当前
   实例的 latch。 */
VOID
DiskDiscardStopEvent(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 ExpectedInstance
);

NTSTATUS
DiskHandleSubmitEventSlotIoctl(
    _In_ PVOID DeviceExtension,
    _In_ const YUME_SLOT_OWNER* Owner,
    _Inout_ PYUMEDISK_MESSAGE Message
);
