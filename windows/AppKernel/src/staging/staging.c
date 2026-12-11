#include "disk/disk.h"

struct AK_WRITE_TRACK {
    UINT64 EventId;
    UINT32 TotalSeq;
    UINT32 AckedSeqCount;
    UINT32 StagedCount;
    BOOLEAN Failed;
    BOOLEAN FinalQueued;
    AK_STATUS FinalStatus;
    UINT64 FinalTick;
    BYTE* SeqBitmap;
    struct AK_WRITE_TRACK* Next;
};

#define AK_WRITE_TRACK_RETENTION_MS 5000ull
/* Finalized tracks only exist to answer "have I already acked this event?".
   Keep at most the queue depth's worth plus a small margin; an unbounded list
   turns the per-fragment lookup and prune into O(seconds × IOPS). */
#define AK_WRITE_TRACK_RETENTION_MIN 64u

static UINT32 AkStagingRetentionCap(
    const AK_DISK* disk)
{
    UINT32 cap;

    cap = (UINT32)disk->Params.QueueDepth * 2u + 16u;
    if (cap < AK_WRITE_TRACK_RETENTION_MIN) {
        cap = AK_WRITE_TRACK_RETENTION_MIN;
    }
    return cap;
}

static void AkStagingFreeTrackLocked(
    AK_DISK* disk,
    AK_WRITE_TRACK* track)
{
    if (track == NULL) {
        return;
    }
    AkFree(track->SeqBitmap);
    AkFree(track);
    if (disk != NULL) {
        (void)InterlockedDecrement(&disk->WriteTrackCount);
    }
}

static AK_WRITE_TRACK* AkStagingOldestFinalizedLocked(
    AK_DISK* disk)
{
    AK_WRITE_TRACK* track;
    AK_WRITE_TRACK* oldest;

    oldest = NULL;
    for (track = disk->WriteTracks; track != NULL; track = track->Next) {
        if (!track->FinalQueued) {
            continue;
        }
        if ((oldest == NULL) || (track->FinalTick < oldest->FinalTick)) {
            oldest = track;
        }
    }
    return oldest;
}

static BOOLEAN AkStagingRemoveLocked(
    AK_DISK* disk,
    AK_WRITE_TRACK* victim)
{
    AK_WRITE_TRACK** link;

    link = &disk->WriteTracks;
    while (*link != NULL) {
        if (*link == victim) {
            *link = victim->Next;
            AkStagingFreeTrackLocked(disk, victim);
            return TRUE;
        }
        link = &(*link)->Next;
    }
    return FALSE;
}

static void AkStagingFreeTrack(
    AK_WRITE_TRACK* track)
{
    if (track == NULL) {
        return;
    }
    AkFree(track->SeqBitmap);
    AkFree(track);
}

static void AkStagingPruneLocked(
    AK_DISK* disk,
    UINT64 now)
{
    AK_WRITE_TRACK** link;
    LONG count;
    LONG cap;

    cap = (LONG)AkStagingRetentionCap(disk);
    count = AkAtomicRead(&disk->WriteTrackCount);
    if (count <= cap) {
        return;
    }

    link = &disk->WriteTracks;
    while (*link != NULL) {
        AK_WRITE_TRACK* track;

        track = *link;
        if (track->FinalQueued &&
            (track->FinalTick != 0ull) &&
            (now >= track->FinalTick) &&
            ((now - track->FinalTick) >= AK_WRITE_TRACK_RETENTION_MS)) {
            *link = track->Next;
            AkStagingFreeTrackLocked(disk, track);
            count -= 1;
            continue;
        }
        link = &track->Next;
    }

    while (count > cap) {
        AK_WRITE_TRACK* victim;

        victim = AkStagingOldestFinalizedLocked(disk);
        if ((victim == NULL) || !AkStagingRemoveLocked(disk, victim)) {
            break;
        }
        count -= 1;
    }
}

static AK_WRITE_TRACK* AkStagingFindLocked(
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

static AK_STATUS AkStagingGetOrCreateLocked(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 total_seq,
    AK_WRITE_TRACK** out_track)
{
    AK_WRITE_TRACK* track;
    size_t bitmap_size;

    track = AkStagingFindLocked(disk, event_id);
    if (track != NULL) {
        if (track->TotalSeq != total_seq) {
            return AK_STATUS_INVALID_PARAMETER;
        }
        *out_track = track;
        return AK_STATUS_SUCCESS;
    }

    track = (AK_WRITE_TRACK*)AkAllocZero(sizeof(*track));
    if (track == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    bitmap_size = ((size_t)total_seq + 7u) / 8u;
    track->SeqBitmap = (BYTE*)AkAllocZero(bitmap_size);
    if (track->SeqBitmap == NULL) {
        AkFree(track);
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    track->EventId = event_id;
    track->TotalSeq = total_seq;
    track->FinalStatus = AK_STATUS_SUCCESS;
    track->Next = disk->WriteTracks;
    disk->WriteTracks = track;
    (void)InterlockedIncrement(&disk->WriteTrackCount);

    *out_track = track;
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkDiskStagingCheckFragment(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 seq,
    UINT32 total_seq)
{
    AK_WRITE_TRACK* track;
    AK_STATUS status;

    if ((disk == NULL) || (event_id == 0ull) ||
        (total_seq == 0u) || (seq >= total_seq)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockExclusive(&disk->StagingLock);
    status = AkStagingGetOrCreateLocked(
        disk,
        event_id,
        total_seq,
        &track);
    if (status == AK_STATUS_SUCCESS) {
        if (track->FinalQueued) {
            status = track->Failed ? track->FinalStatus : AK_STATUS_CANCELLED;
        } else if (AkStagingBitTest(track->SeqBitmap, seq)) {
            status = AK_STATUS_CANCELLED;
        }
    }
    ReleaseSRWLockExclusive(&disk->StagingLock);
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
    AK_WRITE_TRACK* track;
    AK_STATUS result;
    BOOLEAN queue_final;
    AK_STATUS final_status;
    UINT32 finalized_staged;
    UINT64 now;

    if ((disk == NULL) || (event_id == 0ull) ||
        (total_seq == 0u) || (seq >= total_seq)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    result = AK_STATUS_SUCCESS;
    queue_final = FALSE;
    final_status = AK_STATUS_SUCCESS;
    finalized_staged = 0u;
    now = AkTickMs();

    AcquireSRWLockExclusive(&disk->StagingLock);

    result = AkStagingGetOrCreateLocked(
        disk,
        event_id,
        total_seq,
        &track);
    if (result != AK_STATUS_SUCCESS) {
        ReleaseSRWLockExclusive(&disk->StagingLock);
        return result;
    }

    if (track->FinalQueued) {
        result = track->Failed ? track->FinalStatus : AK_STATUS_CANCELLED;
        ReleaseSRWLockExclusive(&disk->StagingLock);
        return result;
    }

    if (AkStagingBitTest(track->SeqBitmap, seq)) {
        ReleaseSRWLockExclusive(&disk->StagingLock);
        return AK_STATUS_CANCELLED;
    }

    AkStagingBitSet(track->SeqBitmap, seq);
    track->AckedSeqCount += 1u;

    if (staged && (fragment_status == AK_STATUS_SUCCESS)) {
        track->StagedCount += 1u;
        (void)InterlockedIncrement64(&disk->StagingFragments);
    }

    if (fragment_status != AK_STATUS_SUCCESS) {
        track->Failed = TRUE;
        track->FinalStatus = fragment_status;
    }

    if (track->Failed || (track->AckedSeqCount == track->TotalSeq)) {
        track->FinalQueued = TRUE;
        track->FinalTick = now;
        queue_final = TRUE;
        final_status = track->Failed ? track->FinalStatus : AK_STATUS_SUCCESS;
        finalized_staged = track->StagedCount;
        track->StagedCount = 0u;
    }

    AkStagingPruneLocked(disk, now);
    ReleaseSRWLockExclusive(&disk->StagingLock);

    if (queue_final) {
        if (finalized_staged != 0u) {
            (void)InterlockedExchangeAdd64(
                &disk->StagingFragments,
                -(LONG64)finalized_staged);
        }
        AkDiskRecordFinalWrite(disk, final_status == AK_STATUS_SUCCESS);
        AkDiskQueueResponse(
            disk,
            (final_status == AK_STATUS_SUCCESS)
                ? AkResponseWriteFinalCommitted
                : AkResponseWriteFinalRejected,
            event_id,
            total_seq,
            0u,
            final_status);
    }

    return result;
}

void AkDiskStagingTake(
    AK_DISK* disk,
    AK_STAGING_TAKE* out_take)
{
    AK_WRITE_TRACK* track;
    UINT64 taken;

    if ((disk == NULL) || (out_take == NULL)) {
        return;
    }

    (void)memset(out_take, 0, sizeof(*out_take));

    AcquireSRWLockExclusive(&disk->StagingLock);
    taken = 0ull;
    track = disk->WriteTracks;
    while (track != NULL) {
        if (!track->FinalQueued && (track->StagedCount != 0u)) {
            taken += (UINT64)track->StagedCount;
            track->StagedCount = 0u;
        }
        track = track->Next;
    }
    AkAtomicSet64(&disk->StagingFragments, 0);
    ReleaseSRWLockExclusive(&disk->StagingLock);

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

void AkDiskStagingDestroy(
    AK_DISK* disk)
{
    AK_WRITE_TRACK* track;

    if (disk == NULL) {
        return;
    }

    AcquireSRWLockExclusive(&disk->StagingLock);
    track = disk->WriteTracks;
    disk->WriteTracks = NULL;
    AkAtomicSet(&disk->WriteTrackCount, 0);
    AkAtomicSet64(&disk->StagingFragments, 0);
    ReleaseSRWLockExclusive(&disk->StagingLock);

    while (track != NULL) {
        AK_WRITE_TRACK* next;

        next = track->Next;
        AkStagingFreeTrack(track);
        track = next;
    }
}
