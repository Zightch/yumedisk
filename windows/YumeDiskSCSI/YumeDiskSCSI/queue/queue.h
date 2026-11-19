#pragma once

#include "..\core\protocol.h"
#include "event\\event.h"
#include "lifecycle\\lifecycle.h"
#include "read\\batch.h"
#include "read\\read.h"
#include "write\\write.h"

/* Queue facade: the component headers above own the declarations. Only the
   cancel handler lives directly in queue.c. */
NTSTATUS
DiskHandleCancelSlotIoctl(
    _In_ PVOID DeviceExtension,
    _Inout_ PYUMEDISK_MESSAGE Message
);
