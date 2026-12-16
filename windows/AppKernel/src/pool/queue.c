#include "pool/queue.h"

void AkQueueInitialize(AK_QUEUE_STATE* state)
{
    InitializeSRWLock(&state->Lock);
    InitializeConditionVariable(&state->Available);
}

void AkQueueClose(AK_QUEUE_STATE* state)
{
    AcquireSRWLockExclusive(&state->Lock);
    state->Closed = TRUE;
    /* Every blocked waiter holds a session reference that close must drain. */
    WakeAllConditionVariable(&state->Available);
    ReleaseSRWLockExclusive(&state->Lock);
}

void AkQueueStats(AK_QUEUE_STATE* state, UINT64* queued, UINT64* dropped)
{
    AcquireSRWLockShared(&state->Lock);
    *queued = state->Queued;
    *dropped = state->Dropped;
    ReleaseSRWLockShared(&state->Lock);
}

static AK_STATUS AkQueuePush(
    AK_QUEUE_STATE* state, void* items, size_t size, const void* item)
{
    UINT32 tail;

    AcquireSRWLockExclusive(&state->Lock);
    if (state->Count == AK_QUEUE_CAPACITY) {
        state->Dropped += 1u;
        ReleaseSRWLockExclusive(&state->Lock);
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }
    tail = (state->Head + state->Count) % AK_QUEUE_CAPACITY;
    memcpy((BYTE*)items + tail * size, item, size);
    state->Count += 1u;
    state->Queued += 1u;
    WakeConditionVariable(&state->Available);
    ReleaseSRWLockExclusive(&state->Lock);
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkQueueWait(
    AK_QUEUE_STATE* state, const void* items, size_t size, DWORD timeout_ms, void* item)
{
    UINT64 deadline = (timeout_ms == INFINITE) ? 0ull : AkTickMs() + timeout_ms;
    AK_STATUS status = AK_STATUS_SUCCESS;

    AcquireSRWLockExclusive(&state->Lock);
    /* Already queued records remain readable after close. Recheck the same
       deadline on a spurious wakeup or when another waiter wins the item. */
    while (state->Count == 0u) {
        DWORD remaining = INFINITE;
        if (state->Closed) {
            status = AK_STATUS_NOT_FOUND;
            break;
        }
        if (timeout_ms != INFINITE) {
            UINT64 now = AkTickMs();
            if (now >= deadline) {
                status = AK_STATUS_TIMEOUT;
                break;
            }
            remaining = (DWORD)(deadline - now);
        }
        if (!SleepConditionVariableSRW(&state->Available, &state->Lock, remaining, 0)) {
            status = AkStatusFromWin32(GetLastError());
            break;
        }
    }
    if (status == AK_STATUS_SUCCESS) {
        memcpy(item, (const BYTE*)items + state->Head * size, size);
        state->Head = (state->Head + 1u) % AK_QUEUE_CAPACITY;
        state->Count -= 1u;
    }
    ReleaseSRWLockExclusive(&state->Lock);
    return status;
}

AK_STATUS AkResponseQueuePush(AK_RESPONSE_QUEUE* queue, const AK_RESPONSE* response)
{
    return AkQueuePush(&queue->State, queue->Items, sizeof(*response), response);
}

AK_STATUS AkResponseQueueWait(AK_RESPONSE_QUEUE* queue, DWORD timeout_ms, AK_RESPONSE* response)
{
    return AkQueueWait(&queue->State, queue->Items, sizeof(*response), timeout_ms, response);
}

AK_STATUS AkNoticeQueuePush(AK_NOTICE_QUEUE* queue, const AK_SESSION_NOTICE* notice)
{
    return AkQueuePush(&queue->State, queue->Items, sizeof(*notice), notice);
}

AK_STATUS AkNoticeQueueWait(AK_NOTICE_QUEUE* queue, DWORD timeout_ms, AK_SESSION_NOTICE* notice)
{
    return AkQueueWait(&queue->State, queue->Items, sizeof(*notice), timeout_ms, notice);
}
