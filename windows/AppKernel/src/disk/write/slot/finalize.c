#include "disk/write/slot/finalize.h"

#include "disk/write/track/track.h"

AK_STATUS AkDiskApplyWriteAckResult(
    AK_DISK* disk,
    const YUMEDISK_WRITE_ACK_RANGE* range,
    AK_STATUS range_status)
{
    AK_WRITE_EVENT_RECORD* record;
    AK_STATUS status;
    BOOLEAN remove_record;
    AK_WRITE_EVENT_RECORD** link;
    AK_STATUS final_status;
    BOOLEAN final_failed;

    if ((disk == NULL) || (range == NULL) || (range->EventId == 0ull) ||
        (range->SeqCount == 0u)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockExclusive(&disk->WriteTrackLock);

    record = AkDiskFindActiveWriteEventLocked(disk, range->EventId);
    if (record == NULL) {
        record = AkDiskFindFinalizedWriteEventLocked(disk, range->EventId);
        if (record != NULL) {
            ReleaseSRWLockExclusive(&disk->WriteTrackLock);
            return AK_STATUS_SUCCESS;
        }

        ReleaseSRWLockExclusive(&disk->WriteTrackLock);
        return AK_STATUS_NOT_FOUND;
    }

    if ((UINT64)range->SeqBase + (UINT64)range->SeqCount > (UINT64)record->TotalSeq) {
        ReleaseSRWLockExclusive(&disk->WriteTrackLock);
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (!record->FinalResponseQueued) {
        if (range_status != AK_STATUS_SUCCESS) {
            record->FinalFailed = TRUE;
            record->FinalStatus = range_status;
        }

        record->AckedSeqCount += range->SeqCount;
        if (record->AckedSeqCount > record->TotalSeq) {
            ReleaseSRWLockExclusive(&disk->WriteTrackLock);
            return AK_STATUS_INVALID_PARAMETER;
        }
    }

    remove_record = FALSE;
    final_failed = FALSE;
    final_status = AK_STATUS_SUCCESS;

    if (!record->FinalResponseQueued) {
        if (record->FinalFailed) {
            final_failed = TRUE;
            final_status = record->FinalStatus;
            status = AkDiskFinalizeWriteEventLocked(disk, record, final_status, TRUE);
            if (status != AK_STATUS_SUCCESS) {
                ReleaseSRWLockExclusive(&disk->WriteTrackLock);
                return status;
            }
            remove_record = TRUE;
        } else if (record->AckedSeqCount == record->TotalSeq) {
            status = AkDiskFinalizeWriteEventLocked(disk, record, AK_STATUS_SUCCESS, FALSE);
            if (status != AK_STATUS_SUCCESS) {
                ReleaseSRWLockExclusive(&disk->WriteTrackLock);
                return status;
            }
            remove_record = TRUE;
        }
    } else {
        remove_record = TRUE;
        final_failed = record->FinalFailed;
        final_status = record->FinalStatus;
    }

    if (!remove_record) {
        ReleaseSRWLockExclusive(&disk->WriteTrackLock);
        return AK_STATUS_SUCCESS;
    }

    link = &disk->ActiveWriteEvents;
    while (*link != NULL) {
        if (*link == record) {
            *link = record->Next;
            break;
        }
        link = &(*link)->Next;
    }

    status = AkDiskRememberFinalizedWriteEventLocked(
        disk,
        record->EventId,
        record->TotalSeq,
        final_status,
        final_failed);
    AkFree(record);
    ReleaseSRWLockExclusive(&disk->WriteTrackLock);
    return status;
}
