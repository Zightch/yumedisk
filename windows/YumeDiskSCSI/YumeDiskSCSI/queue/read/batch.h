#pragma once

#include "..\..\core\protocol.h"

/* Settle the acks of the previous batch, then post the slots of the next one.
   AckCount == 0 && SlotCount == 0 is a flush: every partially filled batch of
   the target completes right away and this request settles with EventCount 0.
   Otherwise the request is kept (STATUS_PENDING) until its last slot has been
   filled, the app flushes it, or the app cancels it. */
NTSTATUS
DiskHandleReadBatchIoctl(
    _In_ PVOID DeviceExtension,
    _In_ const YUME_SLOT_OWNER* Owner,
    _Inout_ PYUMEDISK_MESSAGE Message
);
