#include "data/write_event.h"

/*
 * One WRITE SRB is at most 1 MiB and its fragments are sector aligned, so a
 * well-formed event never exceeds 2048 fragments at a 512-byte sector. 4096
 * keeps a factor of two and bounds the per-event sequence bitmap.
 */
#define AK_WRITE_EVENT_MAX_TOTAL_SEQ 4096u

/*
 * The result of one system WRITE SRB is atomic: every seq acked success means
 * the SRB succeeds and the host commits the whole staging; one failed seq means
 * the SRB fails and the host discards the whole staging.
 *
 * A terminal event stays tracked (without its bitmap) only until the miniport
 * confirms it in a WRITE_BATCH_RESULT closed list. That record is what makes a
 * late fragment of the same EventId a failure ack instead of a second tracker,
 * so the host never sees a partial commit. Once confirmed, the record is freed
 * and a fragment that still names it is a protocol error.
 */
struct AK_WRITE_EVENT {
    UINT64 EventId;
    UINT32 TotalSeq;
    UINT32 AckedSeqCount;
    UINT32 InFlight;
    BOOLEAN Failed;
    /* write_event_finished already ran; waiting for the driver's confirmation. */
    BOOLEAN Terminal;
    AK_STATUS Status;
    BYTE* SeqBitmap;
    struct AK_WRITE_EVENT* Next;
};

static BOOLEAN AkWriteEventBitTest(
    const BYTE* bitmap,
    UINT32 index)
{
    return (bitmap[index / 8u] & (BYTE)(1u << (index % 8u))) != 0u;
}

static void AkWriteEventBitSet(
    BYTE* bitmap,
    UINT32 index)
{
    bitmap[index / 8u] |= (BYTE)(1u << (index % 8u));
}

static AK_WRITE_EVENT* AkWriteEventFindLocked(
    AK_DISK* disk,
    UINT64 event_id)
{
    AK_WRITE_EVENT* event;

    for (event = disk->WriteEvents; event != NULL; event = event->Next) {
        if (event->EventId == event_id) {
            return event;
        }
    }
    return NULL;
}

static BOOLEAN AkWriteEventSeqSeenLocked(
    const AK_WRITE_EVENT* event,
    UINT32 seq)
{
    if (event->TotalSeq == 1u) {
        return event->AckedSeqCount != 0u;
    }
    return AkWriteEventBitTest(event->SeqBitmap, seq);
}

/* Caller holds WriteEventLock. */
static void AkWriteEventSeqMarkLocked(
    AK_WRITE_EVENT* event,
    UINT32 seq)
{
    if (event->TotalSeq == 1u) {
        event->AckedSeqCount = 1u;
        return;
    }
    AkWriteEventBitSet(event->SeqBitmap, seq);
    event->AckedSeqCount += 1u;
}

static void AkWriteEventFree(
    AK_WRITE_EVENT* event)
{
    if (event == NULL) {
        return;
    }
    AkFree(event->SeqBitmap);
    AkFree(event);
}

/* Runs the host callback outside the lock. */
static void AkWriteEventNotify(
    AK_DISK* disk,
    const AK_WRITE_EVENT* event,
    AK_STATUS status)
{
    if (disk->Ops.write_event_finished != NULL) {
        disk->Ops.write_event_finished(disk->DiskCtx, event->EventId, status);
    }
}

/*
 * The single terminal-state entry. Caller holds WriteEventLock and returns
 * TRUE when this call made the event terminal, in which case the callback must
 * run outside the lock. The first failure wins; a success only terminates once
 * every seq was seen. A failed event terminates as soon as no fragment is
 * inside stage_write, whether or not every seq ever arrives.
 */
static BOOLEAN AkWriteEventTerminateLocked(
    AK_WRITE_EVENT* event,
    AK_STATUS final_status)
{
    if (event->Terminal) {
        return FALSE;
    }

    if (final_status == AK_STATUS_SUCCESS) {
        if (event->Failed || (event->AckedSeqCount != event->TotalSeq)) {
            return FALSE;
        }
    } else if (!event->Failed) {
        event->Failed = TRUE;
        event->Status = final_status;
    }

    if (event->InFlight != 0u) {
        return FALSE;
    }

    event->Terminal = TRUE;
    AkFree(event->SeqBitmap);
    event->SeqBitmap = NULL;
    return TRUE;
}

/* Caller holds WriteEventLock. */
static BOOLEAN AkWriteEventFailLocked(
    AK_WRITE_EVENT* event,
    AK_STATUS status)
{
    return AkWriteEventTerminateLocked(event, status);
}

/*
 * Claims one fragment before the host callback runs. FALSE means the fragment
 * must not be staged; `*out_status` is the status its ack carries.
 * `*out_protocol_error` marks a fragment for an event the app has already
 * finished or never had a valid identity: the caller records it as a protocol
 * failure but still acks the fragment. `*out_event_failed` says the event is
 * (now) failed, so any earlier ack of the same event still staged in this
 * batch must be turned into a failure too: no partial success may reach the
 * media.
 *
 * The InFlight count keeps a terminal event open until every fragment that
 * already entered stage_write has returned, so the host never sees a discard
 * and then receives bytes for the same event.
 */
BOOLEAN
AkWriteEventBegin(
    _Inout_ AK_DISK* disk,
    _In_ const YUMEDISK_WRITE_SLOT_HEADER* header,
    _Out_ AK_STATUS* out_status,
    _Out_ BOOLEAN* out_protocol_error,
    _Out_ BOOLEAN* out_event_failed)
{
    AK_WRITE_EVENT* event;
    AK_WRITE_EVENT* candidate = NULL;
    size_t bitmap_size = 0u;
    BOOLEAN alloc_attempted = FALSE;
    BOOLEAN record_failed = FALSE;
    BOOLEAN terminal = FALSE;
    AK_STATUS final_status = AK_STATUS_SUCCESS;

    *out_status = AK_STATUS_SUCCESS;
    *out_protocol_error = FALSE;
    *out_event_failed = FALSE;

    /*
     * TotalSeq is the event's fragment count, so an impossible value means no
     * fragment of this event can be staged. Report the event once and keep a
     * terminal record without a bitmap: later fragments of the same EventId
     * are acked with INVALID_PARAMETER and never reach the host callback again.
     */
    if ((header->TotalSeq == 0u) ||
        (header->TotalSeq > AK_WRITE_EVENT_MAX_TOTAL_SEQ)) {
        *out_status = AK_STATUS_INVALID_PARAMETER;
        *out_protocol_error = TRUE;
        *out_event_failed = TRUE;
        AkWriteEventRejectById(disk, header->EventId);
        return FALSE;
    }

    if (header->TotalSeq > 1u) {
        bitmap_size = ((size_t)header->TotalSeq + 7u) / 8u;
    }

    /*
     * The lock only checks state and links bookkeeping. A new tracker's record
     * and bitmap are allocated with the lock dropped, so a slow allocator can
     * never hold up other fragments of the same disk.
     */
    for (;;) {
        AcquireSRWLockExclusive(&disk->WriteEventLock);

        if (disk->WriteEventSticky != 0) {
            /* The write-event layer could not allocate its own bookkeeping. No
               fragment of any event may be staged from now on; the remove/close
               sweep settles what already exists. */
            ReleaseSRWLockExclusive(&disk->WriteEventLock);
            AkWriteEventFree(candidate);
            *out_status = AK_STATUS_INSUFFICIENT_RESOURCES;
            *out_event_failed = TRUE;
            return FALSE;
        }

        event = AkWriteEventFindLocked(disk, header->EventId);
        if (event != NULL) {
            if (candidate != NULL) {
                /*
                 * Another fragment of this event created the record while this
                 * call was allocating outside the lock. Drop the unused one
                 * outside the lock and redo the locked check.
                 */
                ReleaseSRWLockExclusive(&disk->WriteEventLock);
                AkWriteEventFree(candidate);
                candidate = NULL;
                alloc_attempted = FALSE;
                continue;
            }
            break;
        }

        if (header->EventId <= disk->WriteEventHighWater) {
            /*
             * The EventId is older than every event this disk has opened and
             * no record is left: it reached its terminal state and the driver
             * already confirmed it. Never open a second tracker for it.
             */
            ReleaseSRWLockExclusive(&disk->WriteEventLock);
            AkWriteEventFree(candidate);
            *out_status = AK_STATUS_CANCELLED;
            *out_protocol_error = TRUE;
            *out_event_failed = TRUE;
            return FALSE;
        }

        if (!alloc_attempted) {
            ReleaseSRWLockExclusive(&disk->WriteEventLock);
            alloc_attempted = TRUE;
            candidate = (AK_WRITE_EVENT*)AkAllocZero(sizeof(*candidate));
            if (candidate == NULL) {
                record_failed = TRUE;
            } else if (bitmap_size != 0u) {
                /* Attached right away so freeing the candidate frees it too. */
                candidate->SeqBitmap = (BYTE*)AkAllocZero(bitmap_size);
            }
            continue;
        }

        if (record_failed) {
            disk->WriteEventSticky = 1;
            if (header->EventId > disk->WriteEventHighWater) {
                disk->WriteEventHighWater = header->EventId;
            }
            ReleaseSRWLockExclusive(&disk->WriteEventLock);
            *out_status = AK_STATUS_INSUFFICIENT_RESOURCES;
            *out_event_failed = TRUE;
            return FALSE;
        }

        if ((bitmap_size != 0u) && (candidate->SeqBitmap == NULL)) {
            /*
             * The record itself exists, so this EventId still gets exactly
             * one terminal callback and later fragments are rejected. No
             * fragment of the event can be staged because tracking is
             * unavailable.
             */
            event = candidate;
            candidate = NULL;
            event->EventId = header->EventId;
            event->TotalSeq = header->TotalSeq;
            event->Failed = TRUE;
            event->Status = AK_STATUS_INSUFFICIENT_RESOURCES;
            event->Terminal = TRUE;
            event->Next = disk->WriteEvents;
            disk->WriteEvents = event;
            if (header->EventId > disk->WriteEventHighWater) {
                disk->WriteEventHighWater = header->EventId;
            }
            *out_status = AK_STATUS_INSUFFICIENT_RESOURCES;
            *out_event_failed = TRUE;
            ReleaseSRWLockExclusive(&disk->WriteEventLock);
            AkWriteEventNotify(disk, event, AK_STATUS_INSUFFICIENT_RESOURCES);
            return FALSE;
        }

        event = candidate;
        candidate = NULL;
        event->EventId = header->EventId;
        event->TotalSeq = header->TotalSeq;
        event->Status = AK_STATUS_SUCCESS;
        event->Next = disk->WriteEvents;
        disk->WriteEvents = event;
        if (header->EventId > disk->WriteEventHighWater) {
            disk->WriteEventHighWater = header->EventId;
        }
        break;
    }

    if (event->Terminal) {
        /* The callback already ran; only a failure ack is left. */
        *out_status = event->Failed ? event->Status
                                    : AK_STATUS_CANCELLED;
        *out_event_failed = (BOOLEAN)(event->Failed != FALSE);
        ReleaseSRWLockExclusive(&disk->WriteEventLock);
        return FALSE;
    }

    if ((event->TotalSeq != header->TotalSeq) ||
        (header->Seq >= event->TotalSeq)) {
        *out_status = AK_STATUS_INVALID_PARAMETER;
        *out_protocol_error = TRUE;
        *out_event_failed = TRUE;
        terminal = AkWriteEventFailLocked(event,
                                          AK_STATUS_INVALID_PARAMETER);
        final_status = event->Failed ? event->Status
                                     : AK_STATUS_INVALID_PARAMETER;
        ReleaseSRWLockExclusive(&disk->WriteEventLock);
        if (terminal) {
            AkWriteEventNotify(disk, event, final_status);
        }
        return FALSE;
    }

    if (event->Failed) {
        /* The event already failed: never stage again, only ack. */
        *out_status = event->Status;
        *out_event_failed = TRUE;
        ReleaseSRWLockExclusive(&disk->WriteEventLock);
        return FALSE;
    }

    if (AkWriteEventSeqSeenLocked(event, header->Seq)) {
        *out_status = AK_STATUS_CANCELLED;
        ReleaseSRWLockExclusive(&disk->WriteEventLock);
        return FALSE;
    }

    AkWriteEventSeqMarkLocked(event, header->Seq);
    event->InFlight += 1u;

    ReleaseSRWLockExclusive(&disk->WriteEventLock);
    return TRUE;
}

/* Releases a fragment claimed by AkWriteEventBegin and runs the terminal
   callback when this fragment decides the event's final state. */
void
AkWriteEventEnd(
    _Inout_ AK_DISK* disk,
    _In_ const YUMEDISK_WRITE_SLOT_HEADER* header,
    _In_ AK_STATUS fragment_status)
{
    AK_WRITE_EVENT* event;
    BOOLEAN terminal = FALSE;
    AK_STATUS final_status = fragment_status;

    AcquireSRWLockExclusive(&disk->WriteEventLock);
    event = AkWriteEventFindLocked(disk, header->EventId);
    if ((event == NULL) || event->Terminal) {
        ReleaseSRWLockExclusive(&disk->WriteEventLock);
        return;
    }

    if (event->InFlight > 0u) {
        event->InFlight -= 1u;
    }

    if (fragment_status != AK_STATUS_SUCCESS) {
        if (!event->Failed) {
            event->Failed = TRUE;
            event->Status = fragment_status;
        }
    }

    if (event->Failed) {
        final_status = event->Status;
    } else {
        final_status = AK_STATUS_SUCCESS;
    }

    terminal = AkWriteEventTerminateLocked(event, final_status);
    ReleaseSRWLockExclusive(&disk->WriteEventLock);

    if (terminal) {
        AkWriteEventNotify(disk, event, final_status);
    }
}

void
AkWriteEventFinishById(
    _Inout_ AK_DISK* disk,
    _In_ UINT64 event_id,
    _In_ AK_STATUS status)
{
    AK_WRITE_EVENT* event;
    BOOLEAN terminal = FALSE;
    AK_STATUS final_status = status;

    if (event_id == 0ull) {
        return;
    }

    AcquireSRWLockExclusive(&disk->WriteEventLock);
    event = AkWriteEventFindLocked(disk, event_id);
    if (event == NULL) {
        /*
         * Not tracked: the event already reached its terminal state and was
         * confirmed, or its first fragment never got tracker memory. Neither
         * case has staging left, so there is nothing to report.
         */
        ReleaseSRWLockExclusive(&disk->WriteEventLock);
        return;
    }

    if (!event->Terminal) {
        terminal = AkWriteEventFailLocked(event, status);
        final_status = event->Failed ? event->Status : status;
    }
    ReleaseSRWLockExclusive(&disk->WriteEventLock);

    if (terminal) {
        AkWriteEventNotify(disk, event, final_status);
    }
}

void
AkWriteEventRejectById(
    _Inout_ AK_DISK* disk,
    _In_ UINT64 event_id)
{
    AK_WRITE_EVENT* event;
    BOOLEAN terminal = FALSE;

    if (event_id == 0ull) {
        return;
    }

    AcquireSRWLockExclusive(&disk->WriteEventLock);
    event = AkWriteEventFindLocked(disk, event_id);
    if (event != NULL) {
        terminal = AkWriteEventFailLocked(event,
                                          AK_STATUS_INVALID_PARAMETER);
    } else if ((disk->WriteEventSticky == 0) &&
               (event_id > disk->WriteEventHighWater)) {
        disk->WriteEventHighWater = event_id;
        event = (AK_WRITE_EVENT*)AkAllocZero(sizeof(*event));
        if (event == NULL) {
            disk->WriteEventSticky = 1;
        } else {
            event->EventId = event_id;
            event->Failed = TRUE;
            event->Status = AK_STATUS_INVALID_PARAMETER;
            event->Terminal = TRUE;
            event->Next = disk->WriteEvents;
            disk->WriteEvents = event;
            terminal = TRUE;
        }
    }
    ReleaseSRWLockExclusive(&disk->WriteEventLock);

    if (terminal) {
        AkWriteEventNotify(disk, event, AK_STATUS_INVALID_PARAMETER);
    }
}

/*
 * Driver confirmation: these EventIds are atomic and fully consumed, so their
 * terminal records can go. A confirmed EventId that shows up again afterwards
 * is a protocol error (see AkWriteEventBegin's high-water check); it is never
 * staged a second time.
 */
void
AkWriteEventConfirm(
    _Inout_ AK_DISK* disk,
    _In_ const UINT64* event_ids,
    _In_ UINT32 count)
{
    AK_WRITE_EVENT* freed = NULL;
    UINT32 index;

    if ((disk == NULL) || (event_ids == NULL) || (count == 0u)) {
        return;
    }

    AcquireSRWLockExclusive(&disk->WriteEventLock);
    for (index = 0u; index < count; ++index) {
        AK_WRITE_EVENT** link;
        UINT64 event_id = event_ids[index];

        if (event_id == 0ull) {
            continue;
        }

        link = &disk->WriteEvents;
        while (*link != NULL) {
            AK_WRITE_EVENT* event = *link;

            if (event->EventId != event_id) {
                link = &event->Next;
                continue;
            }
            if (event->Terminal && (event->InFlight == 0u)) {
                *link = event->Next;
                event->Next = freed;
                freed = event;
            }
            break;
        }
    }
    ReleaseSRWLockExclusive(&disk->WriteEventLock);

    while (freed != NULL) {
        AK_WRITE_EVENT* next = freed->Next;

        AkWriteEventFree(freed);
        freed = next;
    }
}

/*
 * Removal/close: the driver stops sending data-plane commands and the host
 * learns about it through DeviceRemoved/close, so no per-event terminal
 * callback is guaranteed here. The records are simply released; staging is
 * discarded with the rest of the disk.
 */
void
AkWriteEventsFinishAll(
    _Inout_ AK_DISK* disk,
    _In_ AK_STATUS status)
{
    AK_WRITE_EVENT* event;

    (void)status;

    if (disk == NULL) {
        return;
    }

    AcquireSRWLockExclusive(&disk->WriteEventLock);
    event = disk->WriteEvents;
    disk->WriteEvents = NULL;
    ReleaseSRWLockExclusive(&disk->WriteEventLock);

    while (event != NULL) {
        AK_WRITE_EVENT* next = event->Next;

        AkWriteEventFree(event);
        event = next;
    }
}

void
AkWriteEventsDestroy(
    _Inout_ AK_DISK* disk)
{
    AkWriteEventsFinishAll(disk, AK_STATUS_CANCELLED);
}
