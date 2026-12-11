#include "pool/queue.h"

static DWORD AkQueueRemainingMs(UINT64 deadline, DWORD timeout_ms)
{
    UINT64 now;
    UINT64 remaining;

    if (timeout_ms == INFINITE) {
        return INFINITE;
    }

    now = AkTickMs();
    if (now >= deadline) {
        return 0u;
    }

    remaining = deadline - now;
    if (remaining > (UINT64)MAXDWORD) {
        return MAXDWORD;
    }
    return (DWORD)remaining;
}

static UINT64 AkQueueDeadline(DWORD timeout_ms)
{
    if (timeout_ms == INFINITE) {
        return UINT64_MAX;
    }
    return AkTickMs() + (UINT64)timeout_ms;
}

static AK_STATUS AkResponseQueueGrowLocked(AK_RESPONSE_QUEUE* queue)
{
    AK_RESPONSE* items;
    UINT32 capacity;
    UINT32 index;

    capacity = (queue->Capacity == 0u) ? 16u : (queue->Capacity * 2u);
    if (capacity <= queue->Capacity) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    items = (AK_RESPONSE*)AkAllocZero((size_t)capacity * sizeof(items[0]));
    if (items == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    for (index = 0u; index < queue->Count; ++index) {
        items[index] = queue->Items[
            (queue->Head + index) % queue->Capacity];
    }

    AkFree(queue->Items);
    queue->Items = items;
    queue->Capacity = capacity;
    queue->Head = 0u;
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkNoticeQueueGrowLocked(AK_NOTICE_QUEUE* queue)
{
    AK_SESSION_NOTICE* items;
    UINT32 capacity;
    UINT32 index;

    capacity = (queue->Capacity == 0u) ? 16u : (queue->Capacity * 2u);
    if (capacity <= queue->Capacity) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    items = (AK_SESSION_NOTICE*)AkAllocZero((size_t)capacity * sizeof(items[0]));
    if (items == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    for (index = 0u; index < queue->Count; ++index) {
        items[index] = queue->Items[
            (queue->Head + index) % queue->Capacity];
    }

    AkFree(queue->Items);
    queue->Items = items;
    queue->Capacity = capacity;
    queue->Head = 0u;
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkResponseQueueInitialize(
    AK_RESPONSE_QUEUE* queue,
    UINT32 capacity)
{
    if ((queue == NULL) || (capacity == 0u)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    (void)memset(queue, 0, sizeof(*queue));
    queue->Items = (AK_RESPONSE*)AkAllocZero(
        (size_t)capacity * sizeof(queue->Items[0]));
    if (queue->Items == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    queue->Event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (queue->Event == NULL) {
        AkFree(queue->Items);
        queue->Items = NULL;
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    InitializeCriticalSection(&queue->Lock);
    queue->Initialized = TRUE;
    queue->Capacity = capacity;
    return AK_STATUS_SUCCESS;
}

void AkResponseQueueDestroy(AK_RESPONSE_QUEUE* queue)
{
    if ((queue == NULL) || !queue->Initialized) {
        return;
    }

    if (queue->Event != NULL) {
        SetEvent(queue->Event);
    }

    DeleteCriticalSection(&queue->Lock);
    queue->Initialized = FALSE;
    if (queue->Event != NULL) {
        CloseHandle(queue->Event);
        queue->Event = NULL;
    }
    AkFree(queue->Items);
    queue->Items = NULL;
    queue->Capacity = 0u;
    queue->Head = 0u;
    queue->Count = 0u;
}

AK_STATUS AkResponseQueuePush(
    AK_RESPONSE_QUEUE* queue,
    const AK_RESPONSE* response)
{
    UINT32 tail;
    AK_STATUS status;

    if ((queue == NULL) || (response == NULL) || (queue->Event == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    EnterCriticalSection(&queue->Lock);
    if (queue->Count == queue->Capacity) {
        status = AkResponseQueueGrowLocked(queue);
        if (status != AK_STATUS_SUCCESS) {
            queue->Dropped += 1u;
            LeaveCriticalSection(&queue->Lock);
            return status;
        }
    }

    tail = (queue->Head + queue->Count) % queue->Capacity;
    queue->Items[tail] = *response;
    queue->Count += 1u;
    queue->Queued += 1u;
    LeaveCriticalSection(&queue->Lock);

    SetEvent(queue->Event);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkResponseQueueWait(
    AK_RESPONSE_QUEUE* queue,
    DWORD timeout_ms,
    AK_RESPONSE* out_response)
{
    UINT64 deadline;
    DWORD wait_status;

    if ((queue == NULL) || (out_response == NULL) || (queue->Event == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    deadline = AkQueueDeadline(timeout_ms);
    for (;;) {
        EnterCriticalSection(&queue->Lock);
        if (queue->Count != 0u) {
            *out_response = queue->Items[queue->Head];
            queue->Head = (queue->Head + 1u) % queue->Capacity;
            queue->Count -= 1u;
            if (queue->Count != 0u) {
                SetEvent(queue->Event);
            }
            LeaveCriticalSection(&queue->Lock);
            return AK_STATUS_SUCCESS;
        }
        if (queue->Closed) {
            LeaveCriticalSection(&queue->Lock);
            return AK_STATUS_NOT_FOUND;
        }
        LeaveCriticalSection(&queue->Lock);

        wait_status = WaitForSingleObject(
            queue->Event,
            AkQueueRemainingMs(deadline, timeout_ms));
        if (wait_status == WAIT_TIMEOUT) {
            return AK_STATUS_TIMEOUT;
        }
        if (wait_status != WAIT_OBJECT_0) {
            return AkStatusFromWin32(GetLastError());
        }
    }
}

AK_STATUS AkResponseQueuePoll(
    AK_RESPONSE_QUEUE* queue,
    AK_RESPONSE* out_response)
{
    if ((queue == NULL) || (out_response == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    EnterCriticalSection(&queue->Lock);
    if (queue->Count == 0u) {
        AK_STATUS status;

        status = queue->Closed
            ? AK_STATUS_NOT_FOUND
            : AK_STATUS_NO_MORE_ENTRIES;
        LeaveCriticalSection(&queue->Lock);
        return status;
    }

    *out_response = queue->Items[queue->Head];
    queue->Head = (queue->Head + 1u) % queue->Capacity;
    queue->Count -= 1u;
    if (queue->Count != 0u) {
        SetEvent(queue->Event);
    }
    LeaveCriticalSection(&queue->Lock);
    return AK_STATUS_SUCCESS;
}

void AkResponseQueueClose(AK_RESPONSE_QUEUE* queue)
{
    if ((queue == NULL) || !queue->Initialized) {
        return;
    }

    EnterCriticalSection(&queue->Lock);
    queue->Closed = TRUE;
    LeaveCriticalSection(&queue->Lock);
    SetEvent(queue->Event);
}

AK_STATUS AkNoticeQueueInitialize(
    AK_NOTICE_QUEUE* queue,
    UINT32 capacity)
{
    if ((queue == NULL) || (capacity == 0u)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    (void)memset(queue, 0, sizeof(*queue));
    queue->Items = (AK_SESSION_NOTICE*)AkAllocZero(
        (size_t)capacity * sizeof(queue->Items[0]));
    if (queue->Items == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    queue->Event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (queue->Event == NULL) {
        AkFree(queue->Items);
        queue->Items = NULL;
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    InitializeCriticalSection(&queue->Lock);
    queue->Initialized = TRUE;
    queue->Capacity = capacity;
    return AK_STATUS_SUCCESS;
}

void AkNoticeQueueDestroy(AK_NOTICE_QUEUE* queue)
{
    if ((queue == NULL) || !queue->Initialized) {
        return;
    }

    if (queue->Event != NULL) {
        SetEvent(queue->Event);
    }

    DeleteCriticalSection(&queue->Lock);
    queue->Initialized = FALSE;
    if (queue->Event != NULL) {
        CloseHandle(queue->Event);
        queue->Event = NULL;
    }
    AkFree(queue->Items);
    queue->Items = NULL;
    queue->Capacity = 0u;
    queue->Head = 0u;
    queue->Count = 0u;
}

AK_STATUS AkNoticeQueuePush(
    AK_NOTICE_QUEUE* queue,
    const AK_SESSION_NOTICE* notice)
{
    UINT32 tail;
    AK_STATUS status;

    if ((queue == NULL) || (notice == NULL) || (queue->Event == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    EnterCriticalSection(&queue->Lock);
    if (queue->Count == queue->Capacity) {
        status = AkNoticeQueueGrowLocked(queue);
        if (status != AK_STATUS_SUCCESS) {
            queue->Dropped += 1u;
            LeaveCriticalSection(&queue->Lock);
            return status;
        }
    }

    tail = (queue->Head + queue->Count) % queue->Capacity;
    queue->Items[tail] = *notice;
    queue->Count += 1u;
    queue->Queued += 1u;
    LeaveCriticalSection(&queue->Lock);

    SetEvent(queue->Event);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkNoticeQueueWait(
    AK_NOTICE_QUEUE* queue,
    DWORD timeout_ms,
    AK_SESSION_NOTICE* out_notice)
{
    UINT64 deadline;
    DWORD wait_status;

    if ((queue == NULL) || (out_notice == NULL) || (queue->Event == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    deadline = AkQueueDeadline(timeout_ms);
    for (;;) {
        EnterCriticalSection(&queue->Lock);
        if (queue->Count != 0u) {
            *out_notice = queue->Items[queue->Head];
            queue->Head = (queue->Head + 1u) % queue->Capacity;
            queue->Count -= 1u;
            if (queue->Count != 0u) {
                SetEvent(queue->Event);
            }
            LeaveCriticalSection(&queue->Lock);
            return AK_STATUS_SUCCESS;
        }
        if (queue->Closed) {
            LeaveCriticalSection(&queue->Lock);
            return AK_STATUS_NOT_FOUND;
        }
        LeaveCriticalSection(&queue->Lock);

        wait_status = WaitForSingleObject(
            queue->Event,
            AkQueueRemainingMs(deadline, timeout_ms));
        if (wait_status == WAIT_TIMEOUT) {
            return AK_STATUS_TIMEOUT;
        }
        if (wait_status != WAIT_OBJECT_0) {
            return AkStatusFromWin32(GetLastError());
        }
    }
}

AK_STATUS AkNoticeQueuePoll(
    AK_NOTICE_QUEUE* queue,
    AK_SESSION_NOTICE* out_notice)
{
    if ((queue == NULL) || (out_notice == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    EnterCriticalSection(&queue->Lock);
    if (queue->Count == 0u) {
        AK_STATUS status;

        status = queue->Closed
            ? AK_STATUS_NOT_FOUND
            : AK_STATUS_NO_MORE_ENTRIES;
        LeaveCriticalSection(&queue->Lock);
        return status;
    }

    *out_notice = queue->Items[queue->Head];
    queue->Head = (queue->Head + 1u) % queue->Capacity;
    queue->Count -= 1u;
    if (queue->Count != 0u) {
        SetEvent(queue->Event);
    }
    LeaveCriticalSection(&queue->Lock);
    return AK_STATUS_SUCCESS;
}

void AkNoticeQueueClose(AK_NOTICE_QUEUE* queue)
{
    if ((queue == NULL) || !queue->Initialized) {
        return;
    }

    EnterCriticalSection(&queue->Lock);
    queue->Closed = TRUE;
    LeaveCriticalSection(&queue->Lock);
    SetEvent(queue->Event);
}
