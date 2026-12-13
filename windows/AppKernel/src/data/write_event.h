#pragma once

#include "disk/disk.h"

/*
 * Per-event write tracking. One EventId is one system WRITE SRB and its result
 * is atomic: all seq succeeded means the SRB succeeds and the host commits the
 * whole staging; one failed seq means the SRB fails and the host discards the
 * whole staging. The sequence bitmap is the write task's own; it no longer
 * records staging ownership.
 *
 * Success is terminal once every seq was seen and no fragment is still inside
 * stage_write. Failure is terminal as soon as it is known and no fragment is
 * inside stage_write, whether or not every seq ever arrives: a cancelled or
 * failed event must not wait for fragments the driver will never post. The
 * callback runs exactly once, outside the lock.
 *
 * A terminal event keeps a small record until the miniport lists its EventId
 * in a WRITE_BATCH_RESULT closed list. Until then, late fragments of the same
 * EventId only receive the failure ack. After the confirmation the record is
 * freed; a fragment still naming a confirmed EventId is a protocol error and
 * is never staged again. Removal/close does not call write_event_finished per
 * event: AkWriteEventsFinishAll releases the records and the host cleans its
 * staging through DeviceRemoved/close.
 */
BOOLEAN AkWriteEventBegin(
    _Inout_ AK_DISK* disk,
    _In_ const YUMEDISK_WRITE_SLOT_HEADER* header,
    _Out_ AK_STATUS* out_status,
    _Out_ BOOLEAN* out_protocol_error,
    _Out_ BOOLEAN* out_event_failed);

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

/* Rejects an EventId whose header cannot describe a real event (TotalSeq 0).
   Reports INVALID_PARAMETER once and keeps a terminal record so later
   fragments of the same event are rejected without a second callback. */
void AkWriteEventRejectById(
    _Inout_ AK_DISK* disk,
    _In_ UINT64 event_id);

/* Driver confirmation: releases the terminal records for these EventIds. */
void AkWriteEventConfirm(
    _Inout_ AK_DISK* disk,
    _In_ const UINT64* event_ids,
    _In_ UINT32 count);

/* Removal/close: releases every record without a per-event callback. */
void AkWriteEventsFinishAll(
    _Inout_ AK_DISK* disk,
    _In_ AK_STATUS status);

void AkWriteEventsDestroy(
    _Inout_ AK_DISK* disk);
