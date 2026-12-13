#pragma once

#include "disk/disk.h"

/*
 * Per-event write tracking. It exists only so AppKernel can decide, once, when
 * a write event is terminal: success means every seq was seen, any failure
 * means no further fragment will be staged. The sequence bitmap is the write
 * task's own; it no longer records staging ownership.
 *
 * An event is terminal only after every seq of its TotalSeq has been seen and
 * no fragment is still inside stage_write. A failed event therefore stays
 * tracked until its remaining fragments arrive; those fragments get the
 * failure ack and are never staged again. A terminal event cannot have an
 * unseen fragment, so no separate finished-event history is needed.
 */
BOOLEAN AkWriteEventBegin(
    _Inout_ AK_DISK* disk,
    _In_ const YUMEDISK_WRITE_SLOT_HEADER* header,
    _Out_ AK_STATUS* out_status);

void AkWriteEventEnd(
    _Inout_ AK_DISK* disk,
    _In_ const YUMEDISK_WRITE_SLOT_HEADER* header,
    _In_ AK_STATUS fragment_status);

/* Terminal failure known without a fragment header (a gone ack). Only events
   still tracked are affected; an untracked EventId already had its terminal
   state or was never staged. */
void AkWriteEventFinishById(
    _Inout_ AK_DISK* disk,
    _In_ UINT64 event_id,
    _In_ AK_STATUS status);

void AkWriteEventsFinishAll(
    _Inout_ AK_DISK* disk,
    _In_ AK_STATUS status);

void AkWriteEventsDestroy(
    _Inout_ AK_DISK* disk);
