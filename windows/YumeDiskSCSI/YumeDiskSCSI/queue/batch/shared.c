/*++
    queue/batch/shared.c - 批槽地址与载荷容量等共享计算。
--*/

#include "../../core/defs.h"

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
