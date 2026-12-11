#include "disk/disk.h"

struct AK_WRITE_TRACK {
    UINT64 EventId;
    UINT32 TotalSeq;
    UINT32 AckedSeqCount;
    UINT32 StagedCount;
    BOOLEAN Failed;
    AK_STATUS FinalStatus;
    /* NULL when TotalSeq == 1: the single-seq fast path only needs the count. */
    BYTE* SeqBitmap;
    struct AK_WRITE_TRACK* Next;
};

typedef struct AK_STAGING_LOCK_SCOPE {
    LONG64 EnterTick;
    BOOLEAN Probe;
} AK_STAGING_LOCK_SCOPE;

static AK_STAGING_LOCK_SCOPE AkStagingLockEnter(
    AK_DISK* disk)
{
    AK_STAGING_LOCK_SCOPE scope;
    LONG64 start;

    scope.EnterTick = 0;
    scope.Probe = AkProbeEnabled();
    start = scope.Probe ? AkProbeNow() : 0;
    AcquireSRWLockExclusive(&disk->StagingLock);
    if (scope.Probe) {
        LONG64 now;

        now = AkProbeNow();
        (void)InterlockedIncrement64(&disk->StagingProbeAcquires);
        (void)InterlockedAdd64(
            &disk->StagingProbeWaitTicks,
            now - start);
        scope.EnterTick = now;
    }
    return scope;
}

static void AkStagingLockLeave(
    AK_DISK* disk,
    const AK_STAGING_LOCK_SCOPE* scope)
{
    if (scope->Probe) {
        (void)InterlockedAdd64(
            &disk->StagingProbeHoldTicks,
            AkProbeNow() - scope->EnterTick);
    }
    ReleaseSRWLockExclusive(&disk->StagingLock);
}

static AK_WRITE_TRACK* AkStagingFindActiveLocked(
    AK_DISK* disk,
    UINT64 event_id)
{
    AK_WRITE_TRACK* track;

    track = disk->WriteTracks;
    while (track != NULL) {
        if (track->EventId == event_id) {
            return track;
        }
        track = track->Next;
    }
    return NULL;
}

/* The finalized ring keeps the last QueueDepth finalized events in
   finalization order. The next finalization overwrites the oldest slot:
   deterministic, O(1), no timestamps and no allocation. */
static AK_FINALIZED_WRITE* AkStagingFindFinalizedLocked(
    AK_DISK* disk,
    UINT64 event_id)
{
    UINT32 index;
    UINT32 count;

    count = (UINT32)disk->FinalizedWriteCount;
    for (index = 0u; index < count; ++index) {
        AK_FINALIZED_WRITE* entry;

        entry = &disk->FinalizedWrites[index];
        if (entry->EventId == event_id) {
            return entry;
        }
    }
    return NULL;
}

static void AkStagingPushFinalizedLocked(
    AK_DISK* disk,
    const AK_WRITE_TRACK* track,
    AK_STATUS final_status,
    BOOLEAN failed)
{
    AK_FINALIZED_WRITE* entry;

    if ((disk->FinalizedWrites == NULL) ||
        (disk->FinalizedWriteCapacity == 0u)) {
        return;
    }

    entry = &disk->FinalizedWrites[disk->FinalizedWriteHead];
    entry->EventId = track->EventId;
    entry->TotalSeq = track->TotalSeq;
    entry->Failed = failed ? 1u : 0u;
    entry->FinalStatus = final_status;

    disk->FinalizedWriteHead =
        (disk->FinalizedWriteHead + 1u) % disk->FinalizedWriteCapacity;
    if ((UINT32)disk->FinalizedWriteCount < disk->FinalizedWriteCapacity) {
        disk->FinalizedWriteCount += 1u;
    }
}

static BOOLEAN AkStagingBitTest(
    const BYTE* bitmap,
    UINT32 index)
{
    return (bitmap[index / 8u] & (BYTE)(1u << (index % 8u))) != 0u;
}

static void AkStagingBitSet(
    BYTE* bitmap,
    UINT32 index)
{
    bitmap[index / 8u] |= (BYTE)(1u << (index % 8u));
}

static AK_WRITE_TRACK* AkStagingAllocTrackLocked(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 total_seq)
{
    AK_WRITE_TRACK* track;

    track = (AK_WRITE_TRACK*)AkAllocZero(sizeof(*track));
    if (track == NULL) {
        return NULL;
    }

    if (total_seq > 1u) {
        size_t bitmap_size;

        bitmap_size = ((size_t)total_seq + 7u) / 8u;
        track->SeqBitmap = (BYTE*)AkAllocZero(bitmap_size);
        if (track->SeqBitmap == NULL) {
            AkFree(track);
            return NULL;
        }
    }

    track->EventId = event_id;
    track->TotalSeq = total_seq;
    track->FinalStatus = AK_STATUS_SUCCESS;
    track->Next = disk->WriteTracks;
    disk->WriteTracks = track;

    if (AkProbeEnabled()) {
        (void)InterlockedIncrement64(&disk->StagingProbeTrackAllocs);
    }
    return track;
}

static void AkStagingFreeTrack(
    AK_DISK* disk,
    AK_WRITE_TRACK* track)
{
    if (track == NULL) {
        return;
    }
    if (AkProbeEnabled()) {
        (void)InterlockedIncrement64(&disk->StagingProbeTrackFrees);
    }
    AkFree(track->SeqBitmap);
    AkFree(track);
}

static BOOLEAN AkStagingRemoveActiveLocked(
    AK_DISK* disk,
    AK_WRITE_TRACK* victim)
{
    AK_WRITE_TRACK** link;

    link = &disk->WriteTracks;
    while (*link != NULL) {
        if (*link == victim) {
            *link = victim->Next;
            return TRUE;
        }
        link = &(*link)->Next;
    }
    return FALSE;
}

static BOOLEAN AkStagingSeqSeen(
    const AK_WRITE_TRACK* track,
    UINT32 seq)
{
    if (track->TotalSeq == 1u) {
        return track->AckedSeqCount != 0u;
    }
    return AkStagingBitTest(track->SeqBitmap, seq);
}

static void AkStagingSeqRecord(
    AK_WRITE_TRACK* track,
    UINT32 seq)
{
    if (track->TotalSeq > 1u) {
        AkStagingBitSet(track->SeqBitmap, seq);
    }
    track->AckedSeqCount += 1u;
}

AK_STATUS AkDiskStagingCheckFragment(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 seq,
    UINT32 total_seq)
{
    AK_STAGING_LOCK_SCOPE lock;
    AK_FINALIZED_WRITE* finalized;
    AK_WRITE_TRACK* track;
    AK_STATUS status;

    if ((disk == NULL) || (event_id == 0ull) ||
        (total_seq == 0u) || (seq >= total_seq)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    lock = AkStagingLockEnter(disk);
    finalized = AkStagingFindFinalizedLocked(disk, event_id);
    if (finalized != NULL) {
        status = (finalized->TotalSeq != total_seq)
            ? AK_STATUS_INVALID_PARAMETER
            : (finalized->Failed ? finalized->FinalStatus : AK_STATUS_CANCELLED);
        AkStagingLockLeave(disk, &lock);
        return status;
    }

    track = AkStagingFindActiveLocked(disk, event_id);
    if (track == NULL) {
        track = AkStagingAllocTrackLocked(disk, event_id, total_seq);
        if (track == NULL) {
            AkStagingLockLeave(disk, &lock);
            return AK_STATUS_INSUFFICIENT_RESOURCES;
        }
    } else if (track->TotalSeq != total_seq) {
        AkStagingLockLeave(disk, &lock);
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkStagingSeqSeen(track, seq)
        ? AK_STATUS_CANCELLED
        : AK_STATUS_SUCCESS;
    AkStagingLockLeave(disk, &lock);
    return status;
}

AK_STATUS AkDiskStagingTrackFragment(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 seq,
    UINT32 total_seq,
    BOOLEAN staged,
    AK_STATUS fragment_status)
{
    AK_STAGING_LOCK_SCOPE lock;
    AK_FINALIZED_WRITE* finalized;
    AK_WRITE_TRACK* track;
    AK_WRITE_TRACK* finished;
    AK_STATUS result;
    AK_STATUS final_status;
    BOOLEAN failed;
    BOOLEAN queue_final;
    UINT32 finalized_staged;
    LONG64 push_start;

    if ((disk == NULL) || (event_id == 0ull) ||
        (total_seq == 0u) || (seq >= total_seq)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    finished = NULL;
    queue_final = FALSE;
    final_status = AK_STATUS_SUCCESS;
    failed = FALSE;
    finalized_staged = 0u;

    lock = AkStagingLockEnter(disk);

    finalized = AkStagingFindFinalizedLocked(disk, event_id);
    if (finalized != NULL) {
        result = (finalized->TotalSeq != total_seq)
            ? AK_STATUS_INVALID_PARAMETER
            : (finalized->Failed ? finalized->FinalStatus : AK_STATUS_CANCELLED);
        AkStagingLockLeave(disk, &lock);
        return result;
    }

    track = AkStagingFindActiveLocked(disk, event_id);
    if (track == NULL) {
        track = AkStagingAllocTrackLocked(disk, event_id, total_seq);
        if (track == NULL) {
            AkStagingLockLeave(disk, &lock);
            return AK_STATUS_INSUFFICIENT_RESOURCES;
        }
    } else if (track->TotalSeq != total_seq) {
        AkStagingLockLeave(disk, &lock);
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (AkStagingSeqSeen(track, seq)) {
        AkStagingLockLeave(disk, &lock);
        return AK_STATUS_CANCELLED;
    }

    AkStagingSeqRecord(track, seq);

    if (staged && (fragment_status == AK_STATUS_SUCCESS)) {
        track->StagedCount += 1u;
        (void)InterlockedIncrement64(&disk->StagingFragments);
    }

    if (fragment_status != AK_STATUS_SUCCESS) {
        track->Failed = TRUE;
        track->FinalStatus = fragment_status;
    }

    if (track->Failed || (track->AckedSeqCount == track->TotalSeq)) {
        failed = track->Failed;
        final_status = failed ? track->FinalStatus : AK_STATUS_SUCCESS;
        finalized_staged = track->StagedCount;
        track->StagedCount = 0u;

        if (AkStagingRemoveActiveLocked(disk, track)) {
            AkStagingPushFinalizedLocked(
                disk,
                track,
                final_status,
                failed);
            finished = track;
            queue_final = TRUE;
        }
    }

    AkStagingLockLeave(disk, &lock);

    if (finished != NULL) {
        AkStagingFreeTrack(disk, finished);
    }

    if (queue_final) {
        if (finalized_staged != 0u) {
            (void)InterlockedExchangeAdd64(
                &disk->StagingFragments,
                -(LONG64)finalized_staged);
        }
        AkDiskRecordFinalWrite(disk, final_status == AK_STATUS_SUCCESS);
        push_start = AkProbeEnabled() ? AkProbeNow() : 0;
        AkDiskQueueResponse(
            disk,
            (final_status == AK_STATUS_SUCCESS)
                ? AkResponseWriteFinalCommitted
                : AkResponseWriteFinalRejected,
            event_id,
            total_seq,
            0u,
            final_status);
        if (push_start != 0) {
            (void)InterlockedAdd64(
                &disk->StagingProbePushTicks,
                AkProbeNow() - push_start);
            (void)InterlockedIncrement64(&disk->StagingProbePushes);
            (void)InterlockedIncrement64(&disk->StagingProbeFinals);
        }
    }

    return result;
}

void AkDiskStagingFailEvent(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 total_seq,
    AK_STATUS status)
{
    AK_STAGING_LOCK_SCOPE lock;
    AK_FINALIZED_WRITE* finalized;
    AK_WRITE_TRACK* track;
    AK_WRITE_TRACK* finished;
    AK_WRITE_TRACK stack_track;
    UINT32 final_total;
    UINT32 finalized_staged;
    BOOLEAN queue_final;
    LONG64 push_start;

    if ((disk == NULL) || (event_id == 0ull)) {
        return;
    }

    finished = NULL;
    final_total = total_seq;
    finalized_staged = 0u;
    queue_final = FALSE;

    lock = AkStagingLockEnter(disk);
    finalized = AkStagingFindFinalizedLocked(disk, event_id);
    if (finalized != NULL) {
        AkStagingLockLeave(disk, &lock);
        return;
    }

    track = AkStagingFindActiveLocked(disk, event_id);
    if (track != NULL) {
        final_total = track->TotalSeq;
        track->Failed = TRUE;
        track->FinalStatus = status;
        finalized_staged = track->StagedCount;
        track->StagedCount = 0u;
        if (AkStagingRemoveActiveLocked(disk, track)) {
            AkStagingPushFinalizedLocked(disk, track, status, TRUE);
            finished = track;
            queue_final = TRUE;
        }
    } else {
        /* total_seq == 0 is the "ack says this event is gone" form: if no
           active track exists there is no staged record to roll back (the
           event either never reached staging or was already finalized). */
        if (total_seq == 0u) {
            AkStagingLockLeave(disk, &lock);
            return;
        }
        /* No track to free: the ring is preallocated, so the rejection can
           still be recorded and delivered without any allocation. */
        (void)memset(&stack_track, 0, sizeof(stack_track));
        stack_track.EventId = event_id;
        stack_track.TotalSeq = total_seq;
        stack_track.Failed = TRUE;
        stack_track.FinalStatus = status;
        AkStagingPushFinalizedLocked(disk, &stack_track, status, TRUE);
        queue_final = TRUE;
    }
    AkStagingLockLeave(disk, &lock);

    if (finished != NULL) {
        AkStagingFreeTrack(disk, finished);
    }

    if (queue_final) {
        if (finalized_staged != 0u) {
            (void)InterlockedExchangeAdd64(
                &disk->StagingFragments,
                -(LONG64)finalized_staged);
        }
        AkDiskRecordFinalWrite(disk, FALSE);
        push_start = AkProbeEnabled() ? AkProbeNow() : 0;
        AkDiskQueueResponse(
            disk,
            AkResponseWriteFinalRejected,
            event_id,
            final_total,
            0u,
            status);
        if (push_start != 0) {
            (void)InterlockedAdd64(
                &disk->StagingProbePushTicks,
                AkProbeNow() - push_start);
            (void)InterlockedIncrement64(&disk->StagingProbePushes);
            (void)InterlockedIncrement64(&disk->StagingProbeFinals);
        }
    }
}

void AkDiskStagingTake(
    AK_DISK* disk,
    AK_STAGING_TAKE* out_take){
    AK_STAGING_LOCK_SCOPE lock;
    AK_WRITE_TRACK* track;
    UINT64 taken;

    if ((disk == NULL) || (out_take == NULL)) {
        return;
    }

    (void)memset(out_take, 0, sizeof(*out_take));

    lock = AkStagingLockEnter(disk);
    taken = 0ull;
    track = disk->WriteTracks;
    while (track != NULL) {
        if (track->StagedCount != 0u) {
            taken += (UINT64)track->StagedCount;
            track->StagedCount = 0u;
        }
        track = track->Next;
    }
    AkAtomicSet64(&disk->StagingFragments, 0);
    AkStagingLockLeave(disk, &lock);

    if (taken > (UINT64)MAXDWORD) {
        taken = (UINT64)MAXDWORD;
    }
    out_take->Taken = (UINT32)taken;
    out_take->Remaining = 0u;
    out_take->Attempt = (UINT32)AkAtomicRead(&disk->PendingStopAttempt);

    AkAtomicSet(&disk->LastTakeTaken, (LONG)out_take->Taken);
    AkAtomicSet(&disk->LastTakeRemaining, (LONG)out_take->Remaining);
    AkAtomicSet(&disk->TakeCalled, 1);
}

void AkDiskStagingLogProbe(
    AK_DISK* disk)
{
    AK_SESSION* session;
    UINT32 ticks_per_us;
    LONG64 acquires;
    LONG64 wait_ticks;
    LONG64 hold_ticks;
    LONG64 allocs;
    LONG64 frees;
    LONG64 finals;
    LONG64 pushes;
    LONG64 push_ticks;
    LONG64 completions;
    LONG64 filled_slots;
    LONG64 posted_slots;
    LONG64 posted_hist[4];
    LONG64 filled_hist[4];
    LONG64 grow;
    LONG64 shrink;
    LONG64 active_last;
    LONG64 active_max;

    if ((disk == NULL) || !AkProbeEnabled()) {
        return;
    }
    session = disk->Session;
    if ((session == NULL) || (session->LogFn == NULL)) {
        return;
    }

    ticks_per_us = AkProbeTicksPerUs();
    acquires = (LONG64)AkAtomicRead64(&disk->StagingProbeAcquires);
    wait_ticks = (LONG64)AkAtomicRead64(&disk->StagingProbeWaitTicks);
    hold_ticks = (LONG64)AkAtomicRead64(&disk->StagingProbeHoldTicks);
    allocs = (LONG64)AkAtomicRead64(&disk->StagingProbeTrackAllocs);
    frees = (LONG64)AkAtomicRead64(&disk->StagingProbeTrackFrees);
    finals = (LONG64)AkAtomicRead64(&disk->StagingProbeFinals);
    pushes = (LONG64)AkAtomicRead64(&disk->StagingProbePushes);
    push_ticks = (LONG64)AkAtomicRead64(&disk->StagingProbePushTicks);
    completions = (LONG64)AkAtomicRead64(&disk->StagingProbeWriteCompletions);
    filled_slots = (LONG64)AkAtomicRead64(&disk->StagingProbeWriteFilled);
    posted_slots = (LONG64)AkAtomicRead64(&disk->StagingProbeWritePosted);
    posted_hist[0] = (LONG64)AkAtomicRead64(&disk->StagingProbePostedHist[0]);
    posted_hist[1] = (LONG64)AkAtomicRead64(&disk->StagingProbePostedHist[1]);
    posted_hist[2] = (LONG64)AkAtomicRead64(&disk->StagingProbePostedHist[2]);
    posted_hist[3] = (LONG64)AkAtomicRead64(&disk->StagingProbePostedHist[3]);
    filled_hist[0] = (LONG64)AkAtomicRead64(&disk->StagingProbeFilledHist[0]);
    filled_hist[1] = (LONG64)AkAtomicRead64(&disk->StagingProbeFilledHist[1]);
    filled_hist[2] = (LONG64)AkAtomicRead64(&disk->StagingProbeFilledHist[2]);
    filled_hist[3] = (LONG64)AkAtomicRead64(&disk->StagingProbeFilledHist[3]);
    grow = (LONG64)AkAtomicRead64(&disk->StagingProbeWriteGrow);
    shrink = (LONG64)AkAtomicRead64(&disk->StagingProbeWriteShrink);
    active_last = (LONG64)AkAtomicRead64(&disk->StagingProbeWriteActive);
    active_max = (LONG64)AkAtomicRead64(&disk->StagingProbeWriteActiveMax);

    AkLogWrite(
        session->LogFn,
        session->LogCtx,
        AK_LOG_INFO,
        "[ak] staging-probe target=%u locks=%lld wait_us=%lld hold_us=%lld "
        "allocs=%lld frees=%lld finals=%lld pushes=%lld push_us=%lld "
        "wcompletions=%lld wfilled=%lld wposted=%lld "
        "wposthist=%lld/%lld/%lld/%lld wfillhist=%lld/%lld/%lld/%lld "
        "wgrow=%lld wshrink=%lld wactive=%lld/%lld",
        disk->Params.TargetId,
        (long long)acquires,
        (long long)(wait_ticks / (LONG64)ticks_per_us),
        (long long)(hold_ticks / (LONG64)ticks_per_us),
        (long long)allocs,
        (long long)frees,
        (long long)finals,
        (long long)pushes,
        (long long)(push_ticks / (LONG64)ticks_per_us),
        (long long)completions,
        (long long)filled_slots,
        (long long)posted_slots,
        (long long)posted_hist[0],
        (long long)posted_hist[1],
        (long long)posted_hist[2],
        (long long)posted_hist[3],
        (long long)filled_hist[0],
        (long long)filled_hist[1],
        (long long)filled_hist[2],
        (long long)filled_hist[3],
        (long long)grow,
        (long long)shrink,
        (long long)active_last,
        (long long)active_max);
}

void AkDiskStagingDestroy(
    AK_DISK* disk)
{
    AK_WRITE_TRACK* track;
    AK_FINALIZED_WRITE* ring;

    if (disk == NULL) {
        return;
    }

    AcquireSRWLockExclusive(&disk->StagingLock);
    track = disk->WriteTracks;
    disk->WriteTracks = NULL;
    ring = disk->FinalizedWrites;
    disk->FinalizedWrites = NULL;
    disk->FinalizedWriteCapacity = 0u;
    disk->FinalizedWriteHead = 0u;
    disk->FinalizedWriteCount = 0;
    AkAtomicSet64(&disk->StagingFragments, 0);
    ReleaseSRWLockExclusive(&disk->StagingLock);

    while (track != NULL) {
        AK_WRITE_TRACK* next;

        next = track->Next;
        AkStagingFreeTrack(disk, track);
        track = next;
    }
    AkFree(ring);
}
