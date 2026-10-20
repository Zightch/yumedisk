#pragma once

#include "disk/internal.h"

/* Internal to disk/write/slot: batch.c validates and stages the slots the
   miniport filled. Not part of slot.h because nothing outside the component
   should call these. */
AK_STATUS AkDiskValidateWriteSlotHeader(
    AK_DISK* disk,
    const YUMEDISK_WRITE_SLOT_HEADER* header,
    UINT32 slot_capacity);

AK_STATUS AkDiskStageFilledWriteSlot(
    AK_DISK* disk,
    const YUMEDISK_WRITE_SLOT_HEADER* header,
    void** out_target);
