/*++
    queue/batch/shared.c - 批槽地址与载荷容量等共享计算。
--*/

#include "shared.h"

/* Preparing 允许预投读写槽；系统 SRB 仍须等到 Ready。 */
BOOLEAN
YdCanAcceptSlotsLocked(_In_ const YD_UNIT *Unit)
{
    return ((Unit->State == YdUnitReady) || (Unit->State == YdUnitPreparing)) &&
           Unit->MediaPresent && (Unit->Mode == YdPathSlot);
}

PUCHAR
YdReadSlotAddress(
    _In_ const YD_READ_BATCH *Batch,
    _In_ ULONG Slot)
{
    return (PUCHAR)(ULONG_PTR)
        (Batch->ResultVa + YUMEDISK_READ_BATCH_EVENT_BASE_SIZE +
         ((ULONG64)Slot * sizeof(YUMEDISK_READ_SLOT_EVENT)));
}

PUCHAR
YdWriteSlotAddress(
    _In_ const YD_WRITE_BATCH *Batch,
    _In_ ULONG Slot)
{
    return (PUCHAR)(ULONG_PTR)
        (Batch->ResultVa + YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE +
         ((ULONG64)Slot * Batch->SlotCapacity));
}

static __inline ULONG
YdRoundDownSector(_In_ ULONG Value, _In_ ULONG SectorSize)
{
    return (SectorSize == 0) ? 0 : (Value - (Value % SectorSize));
}

ULONG
YdWritePayloadCapacity(
    _In_ ULONG SlotCapacity,
    _In_ ULONG SectorSize)
{
    if (SlotCapacity <= (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE) {
        return 0;
    }
    return YdRoundDownSector(
        SlotCapacity - (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE,
        SectorSize);
}
