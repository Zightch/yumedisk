#pragma once

#include "disk/disk.h"

void AkDiskShrinkReadBatchSlots(
    AK_DISK* disk,
    UINT32 observed_slot_count);

void AkDiskGrowReadBatchSlots(
    AK_DISK* disk,
    LONG cap,
    UINT32 pending_count);

BOOLEAN AkDiskTryClaimReadFlush(
    AK_DISK* disk);

void AkDiskShrinkWriteBatchSlots(
    AK_DISK* disk,
    UINT32 observed_slot_count);

void AkDiskGrowWriteBatchSlots(
    AK_DISK* disk,
    LONG cap,
    UINT32 pending_count);

BOOLEAN AkDiskTryClaimWriteFlush(
    AK_DISK* disk);
