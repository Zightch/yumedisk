#pragma once

#include "..\\..\\core\\protocol.h"

BOOLEAN
DiskCompletePendingEventSlot(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ NTSTATUS Status,
    _In_opt_ const YUMEDISK_DISK_EVENT* EventRecord
);

/* 交付事件；没有挂起 slot 时先记下，等下一次 SubmitEventSlot 立即交付。 */
VOID
DiskDeliverEventOrLatch(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ ULONG EventKind,
    _In_ LONG EventStatus
);

NTSTATUS
DiskHandleSubmitEventSlotIoctl(
    _In_ PVOID DeviceExtension,
    _In_ const YUME_SLOT_OWNER* Owner,
    _Inout_ PYUMEDISK_MESSAGE Message
);
