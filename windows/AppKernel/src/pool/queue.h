#pragma once

#include "common/internal.h"

/* Both queues are fixed-size and embedded in a zero-initialized session. */
#define AK_QUEUE_CAPACITY 64u

typedef struct AK_QUEUE_STATE {
    SRWLOCK Lock;
    CONDITION_VARIABLE Available;
    BOOLEAN Closed;
    UINT32 Head;
    UINT32 Count;
    UINT64 Queued;
    UINT64 Dropped;
} AK_QUEUE_STATE;

typedef struct AK_RESPONSE_QUEUE {
    AK_QUEUE_STATE State;
    AK_RESPONSE Items[AK_QUEUE_CAPACITY];
} AK_RESPONSE_QUEUE;

typedef struct AK_NOTICE_QUEUE {
    AK_QUEUE_STATE State;
    AK_SESSION_NOTICE Items[AK_QUEUE_CAPACITY];
} AK_NOTICE_QUEUE;

void AkQueueInitialize(AK_QUEUE_STATE* state);
void AkQueueClose(AK_QUEUE_STATE* state);
void AkQueueStats(AK_QUEUE_STATE* state, UINT64* queued, UINT64* dropped);

AK_STATUS AkResponseQueuePush(AK_RESPONSE_QUEUE* queue, const AK_RESPONSE* response);
AK_STATUS AkResponseQueueWait(AK_RESPONSE_QUEUE* queue, DWORD timeout_ms, AK_RESPONSE* response);
AK_STATUS AkNoticeQueuePush(AK_NOTICE_QUEUE* queue, const AK_SESSION_NOTICE* notice);
AK_STATUS AkNoticeQueueWait(AK_NOTICE_QUEUE* queue, DWORD timeout_ms, AK_SESSION_NOTICE* notice);
