#include "disk/write/track/track.h"

#include "disk/state/state.h"

static AK_STATUS AkDiskEmitWriteFinalEvent(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 total_seq,
    AK_STATUS final_status,
    BOOLEAN committed)
{
    AK_RESPONSE response_record;
    AK_STATUS status;

    (void)memset(&response_record, 0, sizeof(response_record));
    response_record.Type = committed ? AkResponseWriteFinalCommitted : AkResponseWriteFinalRejected;
    response_record.TargetId = disk->State.TargetId;
    response_record.DiskRuntimeId = disk->State.DiskRuntimeId;
    response_record.EventId = event_id;
    response_record.TotalSeq = total_seq;
    response_record.Status = final_status;

    status = AkResponseQueuePush(disk->Session, &response_record);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    if (committed) {
        AkDiskRecordFinalWriteCommitted(disk);
    } else {
        AkDiskRecordFinalWriteRejected(disk);
    }

    return AK_STATUS_SUCCESS;
}

AK_WRITE_EVENT_RECORD* AkDiskFindActiveWriteEventLocked(
    AK_DISK* disk,
    UINT64 event_id)
{
    AK_WRITE_EVENT_RECORD* record;

    record = disk->ActiveWriteEvents;
    while (record != NULL) {
        if (record->EventId == event_id) {
            return record;
        }

        record = record->Next;
    }

    return NULL;
}

AK_WRITE_EVENT_RECORD* AkDiskFindFinalizedWriteEventLocked(
    AK_DISK* disk,
    UINT64 event_id)
{
    AK_WRITE_EVENT_RECORD* record;

    record = disk->FinalizedWriteEventsHead;
    while (record != NULL) {
        if (record->EventId == event_id) {
            return record;
        }

        record = record->Next;
    }

    return NULL;
}

AK_STATUS AkDiskRememberFinalizedWriteEventLocked(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 total_seq,
    AK_STATUS final_status,
    BOOLEAN final_failed)
{
    AK_WRITE_EVENT_RECORD* record;
    AK_WRITE_EVENT_RECORD* old_record;

    record = AkDiskFindFinalizedWriteEventLocked(disk, event_id);
    if (record != NULL) {
        record->TotalSeq = total_seq;
        record->FinalStatus = final_status;
        record->FinalFailed = final_failed;
        record->FinalResponseQueued = TRUE;
        return AK_STATUS_SUCCESS;
    }

    record = (AK_WRITE_EVENT_RECORD*)AkAllocZero(sizeof(*record));
    if (record == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    record->EventId = event_id;
    record->TotalSeq = total_seq;
    record->AckedSeqCount = total_seq;
    record->FinalStatus = final_status;
    record->FinalFailed = final_failed;
    record->FinalResponseQueued = TRUE;
    record->Next = NULL;

    if (disk->FinalizedWriteEventsTail != NULL) {
        disk->FinalizedWriteEventsTail->Next = record;
    } else {
        disk->FinalizedWriteEventsHead = record;
    }
    disk->FinalizedWriteEventsTail = record;
    disk->FinalizedWriteEventCount += 1u;

    while (disk->FinalizedWriteEventCount > disk->Params.QueueDepth) {
        old_record = disk->FinalizedWriteEventsHead;
        if (old_record == NULL) {
            break;
        }

        disk->FinalizedWriteEventsHead = old_record->Next;
        if (disk->FinalizedWriteEventsHead == NULL) {
            disk->FinalizedWriteEventsTail = NULL;
        }
        disk->FinalizedWriteEventCount -= 1u;
        AkFree(old_record);
    }

    return AK_STATUS_SUCCESS;
}

AK_STATUS AkDiskFinalizeWriteEventLocked(
    AK_DISK* disk,
    AK_WRITE_EVENT_RECORD* record,
    AK_STATUS final_status,
    BOOLEAN final_failed)
{
    AK_STATUS status;

    if ((disk == NULL) || (record == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (record->FinalResponseQueued) {
        return AK_STATUS_SUCCESS;
    }

    record->FinalFailed = final_failed;
    record->FinalStatus = final_status;
    status = AkDiskEmitWriteFinalEvent(
        disk,
        record->EventId,
        record->TotalSeq,
        final_status,
        (BOOLEAN)!final_failed);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    record->FinalResponseQueued = TRUE;
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkDiskEnsureWriteEventTracked(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 total_seq,
    AK_STATUS* out_existing_final_status)
{
    AK_WRITE_EVENT_RECORD* record;
    AK_STATUS status;

    if ((disk == NULL) || (event_id == 0ull) || (total_seq == 0u)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (out_existing_final_status != NULL) {
        *out_existing_final_status = AK_STATUS_SUCCESS;
    }

    AcquireSRWLockExclusive(&disk->WriteTrackLock);

    record = AkDiskFindFinalizedWriteEventLocked(disk, event_id);
    if (record != NULL) {
        if (out_existing_final_status != NULL) {
            *out_existing_final_status = record->FinalStatus;
        }
        ReleaseSRWLockExclusive(&disk->WriteTrackLock);
        return AK_STATUS_ALREADY_EXISTS;
    }

    record = AkDiskFindActiveWriteEventLocked(disk, event_id);
    if (record != NULL) {
        if (record->TotalSeq != total_seq) {
            ReleaseSRWLockExclusive(&disk->WriteTrackLock);
            return AK_STATUS_INVALID_PARAMETER;
        }

        ReleaseSRWLockExclusive(&disk->WriteTrackLock);
        return AK_STATUS_SUCCESS;
    }

    record = (AK_WRITE_EVENT_RECORD*)AkAllocZero(sizeof(*record));
    if (record == NULL) {
        ReleaseSRWLockExclusive(&disk->WriteTrackLock);
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    record->EventId = event_id;
    record->TotalSeq = total_seq;
    record->AckedSeqCount = 0u;
    record->FinalStatus = AK_STATUS_SUCCESS;
    record->FinalFailed = FALSE;
    record->FinalResponseQueued = FALSE;
    record->Next = disk->ActiveWriteEvents;
    disk->ActiveWriteEvents = record;

    ReleaseSRWLockExclusive(&disk->WriteTrackLock);
    status = AK_STATUS_SUCCESS;
    return status;
}

void AkDiskFreeWriteEventList(
    AK_WRITE_EVENT_RECORD* head)
{
    AK_WRITE_EVENT_RECORD* record;
    AK_WRITE_EVENT_RECORD* next_record;

    record = head;
    while (record != NULL) {
        next_record = record->Next;
        AkFree(record);
        record = next_record;
    }
}
