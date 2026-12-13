#pragma once

#include "common/internal.h"

/* Lifecycle responses and Broken notices are bounded by disk count. Fixed
   capacity keeps enqueue failure deterministic; no unbounded growth. */
#define AK_RESPONSE_QUEUE_CAPACITY 64u
#define AK_NOTICE_QUEUE_CAPACITY 64u

typedef struct AK_RESPONSE_QUEUE {
    CRITICAL_SECTION Lock;
    BOOLEAN Initialized;
    BOOLEAN Closed;
    HANDLE Event;
    AK_RESPONSE* Items;
    UINT32 Capacity;
    UINT32 Head;
    UINT32 Count;
    UINT64 Queued;
    UINT64 Dropped;
} AK_RESPONSE_QUEUE;

typedef struct AK_NOTICE_QUEUE {
    CRITICAL_SECTION Lock;
    BOOLEAN Initialized;
    BOOLEAN Closed;
    HANDLE Event;
    AK_SESSION_NOTICE* Items;
    UINT32 Capacity;
    UINT32 Head;
    UINT32 Count;
    UINT64 Queued;
    UINT64 Dropped;
} AK_NOTICE_QUEUE;

AK_STATUS AkResponseQueueInitialize(
    AK_RESPONSE_QUEUE* queue,
    UINT32 capacity);

void AkResponseQueueDestroy(AK_RESPONSE_QUEUE* queue);

AK_STATUS AkResponseQueuePush(
    AK_RESPONSE_QUEUE* queue,
    const AK_RESPONSE* response);

AK_STATUS AkResponseQueueWait(
    AK_RESPONSE_QUEUE* queue,
    DWORD timeout_ms,
    AK_RESPONSE* out_response);

AK_STATUS AkResponseQueuePoll(
    AK_RESPONSE_QUEUE* queue,
    AK_RESPONSE* out_response);

void AkResponseQueueClose(AK_RESPONSE_QUEUE* queue);

AK_STATUS AkNoticeQueueInitialize(
    AK_NOTICE_QUEUE* queue,
    UINT32 capacity);

void AkNoticeQueueDestroy(AK_NOTICE_QUEUE* queue);

AK_STATUS AkNoticeQueuePush(
    AK_NOTICE_QUEUE* queue,
    const AK_SESSION_NOTICE* notice);

AK_STATUS AkNoticeQueueWait(
    AK_NOTICE_QUEUE* queue,
    DWORD timeout_ms,
    AK_SESSION_NOTICE* out_notice);

AK_STATUS AkNoticeQueuePoll(
    AK_NOTICE_QUEUE* queue,
    AK_SESSION_NOTICE* out_notice);

void AkNoticeQueueClose(AK_NOTICE_QUEUE* queue);
