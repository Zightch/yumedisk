#include "data/write_event.h"

/*
 * One WRITE SRB is at most 1 MiB and its fragments are sector aligned, so a
 * well-formed event never exceeds 2048 fragments at a 512-byte sector. 4096
 * keeps a factor of two and bounds the per-event sequence bitmap.
 */
#define AK_WRITE_EVENT_MAX_TOTAL_SEQ 4096u

struct AK_WRITE_EVENT {
    UINT64 EventId;
    UINT32 TotalSeq;
    UINT32 AckedSeqCount;
    UINT32 InFlight;
    BOOLEAN Failed;
    /* The header's TotalSeq was rejected. The event stays tracked without a
       bitmap so late fragments of the same EventId are rejected silently
       instead of opening a second tracker and a second callback. */
    BOOLEAN Rejected;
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

/* Runs the host callback outside the lock and frees the event. */
static void AkWriteEventFinish(
    AK_DISK* disk,
    AK_WRITE_EVENT* event,
    AK_STATUS status)
{
    AkWriteEventNotify(disk, event, status);
    AkWriteEventFree(event);
}

/* Caller holds WriteEventLock. Returns a newly created rejected tracker, or
   NULL when the EventId is already tracked (either rejected before or failed
   for another reason). The caller reports the failure only for a new tracker,
   so one EventId produces exactly one terminal callback. */
static AK_WRITE_EVENT* AkWriteEventRejectLocked(
    AK_DISK* disk,
    UINT64 event_id)
{
    AK_WRITE_EVENT* event;

    event = AkWriteEventFindLocked(disk, event_id);
    if (event != NULL) {
        event->Failed = TRUE;
        event->Status = AK_STATUS_INVALID_PARAMETER;
        return NULL;
    }

    event = (AK_WRITE_EVENT*)AkAllocZero(sizeof(*event));
    if (event == NULL) {
        return NULL;
    }
    event->EventId = event_id;
    event->Rejected = TRUE;
    event->Failed = TRUE;
    event->Status = AK_STATUS_INVALID_PARAMETER;
    event->Next = disk->WriteEvents;
    disk->WriteEvents = event;
    return event;
}

/* Caller holds WriteEventLock. Unlinks and returns an event whose every seq
   has been seen and which has no fragment still inside the host callback. */
static AK_WRITE_EVENT* AkWriteEventTakeFinishedLocked(
    _Inout_ AK_DISK* disk,
    _Inout_ AK_WRITE_EVENT* event)
{
    AK_WRITE_EVENT** link;

    if (event->Rejected ||
        (event->AckedSeqCount != event->TotalSeq) ||
        (event->InFlight != 0u)) {
        return NULL;
    }

    link = &disk->WriteEvents;
    while (*link != NULL) {
        if (*link == event) {
            *link = event->Next;
            break;
        }
        link = &(*link)->Next;
    }
    event->Next = NULL;
    return event;
}

/*
 * Claims one fragment before the host callback runs. FALSE means the fragment
 * must not be staged; `*out_status` is the status its ack carries. The
 * InFlight count keeps a terminal event open until every fragment that already
 * entered stage_write has returned, so the host never sees a discard and then
 * receives bytes for the same event.
 */
BOOLEAN
AkWriteEventBegin(
    _Inout_ AK_DISK* disk,
    _In_ const YUMEDISK_WRITE_SLOT_HEADER* header,
    _Out_ AK_STATUS* out_status)
{
    AK_WRITE_EVENT* event;
    AK_WRITE_EVENT* finished = NULL;
    AK_STATUS final_status = AK_STATUS_SUCCESS;

    *out_status = AK_STATUS_SUCCESS;

    /*
     * TotalSeq is the event's fragment count, so an impossible value means no
     * fragment of this event can be staged. Report the event once and keep a
     * rejected tracker: later fragments of the same EventId are acked with
     * INVALID_PARAMETER and never reach the host callback again.
     */
    if ((header->TotalSeq == 0u) ||
        (header->TotalSeq > AK_WRITE_EVENT_MAX_TOTAL_SEQ)) {
        *out_status = AK_STATUS_INVALID_PARAMETER;
        AkWriteEventRejectById(disk, header->EventId);
        return FALSE;
    }

    AcquireSRWLockExclusive(&disk->WriteEventLock);

    event = AkWriteEventFindLocked(disk, header->EventId);
    if (event == NULL) {
        event = (AK_WRITE_EVENT*)AkAllocZero(sizeof(*event));
        if (event != NULL) {
            if (header->TotalSeq > 1u) {
                size_t bitmap_size = ((size_t)header->TotalSeq + 7u) / 8u;

                event->SeqBitmap = (BYTE*)AkAllocZero(bitmap_size);
                if (event->SeqBitmap == NULL) {
                    AkFree(event);
                    event = NULL;
                }
            }
        }
        if (event == NULL) {
            /*
             * No tracker means no fragment of this event was staged, so the
             * host has nothing to commit or discard. Ack the fragment and
             * leave the EventId alone; a later fragment may still create the
             * event and finish it normally.
             */
            ReleaseSRWLockExclusive(&disk->WriteEventLock);
            *out_status = AK_STATUS_INSUFFICIENT_RESOURCES;
            return FALSE;
        }
        event->EventId = header->EventId;
        event->TotalSeq = header->TotalSeq;
        event->Status = AK_STATUS_SUCCESS;
        event->Next = disk->WriteEvents;
        disk->WriteEvents = event;
    }

    if ((event->TotalSeq != header->TotalSeq) ||
        (header->Seq >= event->TotalSeq)) {
        event->Failed = TRUE;
        event->Status = AK_STATUS_INVALID_PARAMETER;
        *out_status = event->Status;
        final_status = event->Status;
        finished = AkWriteEventTakeFinishedLocked(disk, event);
        ReleaseSRWLockExclusive(&disk->WriteEventLock);
        if (finished != NULL) {
            AkWriteEventFinish(disk, finished, final_status);
        }
        return FALSE;
    }

    if (event->Failed) {
        /*
         * The event already failed. Count this fragment as seen so the event
         * can become terminal once every seq has arrived; never stage it.
         */
        *out_status = event->Status;
        final_status = event->Status;
        if (!AkWriteEventSeqSeenLocked(event, header->Seq)) {
            AkWriteEventSeqMarkLocked(event, header->Seq);
        }
        finished = AkWriteEventTakeFinishedLocked(disk, event);
        ReleaseSRWLockExclusive(&disk->WriteEventLock);
        if (finished != NULL) {
            AkWriteEventFinish(disk, finished, final_status);
        }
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
   callback when this was the last in-flight fragment of a terminal event. */
void
AkWriteEventEnd(
    _Inout_ AK_DISK* disk,
    _In_ const YUMEDISK_WRITE_SLOT_HEADER* header,
    _In_ AK_STATUS fragment_status)
{
    AK_WRITE_EVENT* event;
    AK_WRITE_EVENT* finished = NULL;
    AK_STATUS final_status = fragment_status;

    AcquireSRWLockExclusive(&disk->WriteEventLock);
    event = AkWriteEventFindLocked(disk, header->EventId);
    if (event == NULL) {
        ReleaseSRWLockExclusive(&disk->WriteEventLock);
        return;
    }

    if (event->InFlight > 0u) {
        event->InFlight -= 1u;
    }
    if (fragment_status != AK_STATUS_SUCCESS) {
        event->Failed = TRUE;
        event->Status = fragment_status;
    }

    if (event->Failed) {
        final_status = event->Status;
    } else {
        final_status = AK_STATUS_SUCCESS;
    }

    finished = AkWriteEventTakeFinishedLocked(disk, event);
    ReleaseSRWLockExclusive(&disk->WriteEventLock);

    if (finished != NULL) {
        AkWriteEventFinish(disk, finished, final_status);
    }
}

void
AkWriteEventFinishById(
    _Inout_ AK_DISK* disk,
    _In_ UINT64 event_id,
    _In_ AK_STATUS status)
{
    AK_WRITE_EVENT* event;
    AK_WRITE_EVENT* finished;

    if (event_id == 0ull) {
        return;
    }

    AcquireSRWLockExclusive(&disk->WriteEventLock);
    event = AkWriteEventFindLocked(disk, event_id);
    if (event == NULL) {
        /*
         * Not tracked: the event already reached its terminal state, or its
         * first fragment never got tracker memory. Neither case has staging
         * left, so there is nothing to report.
         */
        ReleaseSRWLockExclusive(&disk->WriteEventLock);
        return;
    }

    if (event->Rejected) {
        /* The rejection already reported this EventId once; a gone ack must
           not report it again. */
        ReleaseSRWLockExclusive(&disk->WriteEventLock);
        return;
    }

    event->Failed = TRUE;
    event->Status = status;

    /*
     * A failed event stays tracked until every seq has arrived. The fragment
     * that completes the bitmap finishes the event; until then, late
     * fragments only receive the failure ack.
     */
    finished = AkWriteEventTakeFinishedLocked(disk, event);
    ReleaseSRWLockExclusive(&disk->WriteEventLock);

    if (finished != NULL) {
        AkWriteEventFinish(disk, finished, status);
    }
}

void
AkWriteEventRejectById(
    _Inout_ AK_DISK* disk,
    _In_ UINT64 event_id)
{
    AK_WRITE_EVENT* rejected;

    if (event_id == 0ull) {
        return;
    }

    AcquireSRWLockExclusive(&disk->WriteEventLock);
    rejected = AkWriteEventRejectLocked(disk, event_id);
    ReleaseSRWLockExclusive(&disk->WriteEventLock);

    if (rejected != NULL) {
        AkWriteEventNotify(disk, rejected, AK_STATUS_INVALID_PARAMETER);
    }
}

void
AkWriteEventsFinishAll(
    _Inout_ AK_DISK* disk,
    _In_ AK_STATUS status)
{
    AK_WRITE_EVENT* event;

    if (disk == NULL) {
        return;
    }

    AcquireSRWLockExclusive(&disk->WriteEventLock);
    event = disk->WriteEvents;
    disk->WriteEvents = NULL;
    while (event != NULL) {
        AK_WRITE_EVENT* next = event->Next;
        BOOLEAN rejected = event->Rejected;

        event->Next = NULL;
        ReleaseSRWLockExclusive(&disk->WriteEventLock);
        if (rejected) {
            /* Its one terminal callback already ran when it was rejected. */
            AkWriteEventFree(event);
        } else {
            AkWriteEventFinish(disk, event, status);
        }
        AcquireSRWLockExclusive(&disk->WriteEventLock);
        event = next;
    }
    ReleaseSRWLockExclusive(&disk->WriteEventLock);
}

void
AkWriteEventsDestroy(
    _Inout_ AK_DISK* disk)
{
    AK_WRITE_EVENT* event;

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
