#pragma once

#include "disk/internal.h"

typedef struct AK_WRITE_EVENT_RECORD {
    UINT64 EventId;
    UINT32 TotalSeq;
    UINT32 AckedSeqCount;
    AK_STATUS FinalStatus;
    BOOLEAN FinalFailed;
    BOOLEAN FinalResponseQueued;
    struct AK_WRITE_EVENT_RECORD* Next;
} AK_WRITE_EVENT_RECORD;

AK_WRITE_EVENT_RECORD* AkDiskFindActiveWriteEventLocked(
    AK_DISK* disk,
    UINT64 event_id);

AK_WRITE_EVENT_RECORD* AkDiskFindFinalizedWriteEventLocked(
    AK_DISK* disk,
    UINT64 event_id);

AK_STATUS AkDiskEnsureWriteEventTracked(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 total_seq,
    AK_STATUS* out_existing_final_status);

AK_STATUS AkDiskRememberFinalizedWriteEventLocked(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 total_seq,
    AK_STATUS final_status,
    BOOLEAN final_failed);

AK_STATUS AkDiskFinalizeWriteEventLocked(
    AK_DISK* disk,
    AK_WRITE_EVENT_RECORD* record,
    AK_STATUS final_status,
    BOOLEAN final_failed);

void AkDiskFreeWriteEventList(
    AK_WRITE_EVENT_RECORD* head);
