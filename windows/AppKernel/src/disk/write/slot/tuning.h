#pragma once

#include "disk/internal.h"

void AkDiskShrinkWriteBatchSlots(
    AK_DISK* disk,
    UINT32 observed_slot_count);

void AkDiskGrowWriteBatchSlots(
    AK_DISK* disk,
    LONG cap,
    UINT32 pending_count);

BOOLEAN AkDiskTryClaimWriteFlush(
    AK_DISK* disk);

LONG AkDiskInitialWriteBatchSlots(
    const AK_DISK_PARAMS* params);

LONG AkDiskInitialWriteBatchActiveSlots(
    const AK_DISK_PARAMS* params);
