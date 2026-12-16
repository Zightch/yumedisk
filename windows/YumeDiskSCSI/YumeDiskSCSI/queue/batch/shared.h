#pragma once

#include "../../core/defs.h"

BOOLEAN YdCanAcceptSlotsLocked(_In_ const YD_UNIT *Unit);
PUCHAR YdReadSlotAddress(_In_ const YD_READ_BATCH *Batch, _In_ ULONG Slot);
PUCHAR YdWriteSlotAddress(_In_ const YD_WRITE_BATCH *Batch, _In_ ULONG Slot);
ULONG YdWritePayloadCapacity(_In_ ULONG SlotCapacity, _In_ ULONG SectorSize);
