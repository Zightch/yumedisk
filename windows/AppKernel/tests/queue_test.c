#include "pool/queue.h"
#include <stdio.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d failed: %s\n", __LINE__, #expr); return 1; \
} } while (0)

static AK_RESPONSE_QUEUE responses;
static AK_NOTICE_QUEUE notices;
static volatile LONG ready;

static DWORD WINAPI WaitForClose(void* context)
{
    AK_RESPONSE response;
    AK_SESSION_NOTICE notice;
    AK_STATUS status;
    InterlockedIncrement(&ready);
    status = context == &responses
        ? AkResponseQueueWait(&responses, INFINITE, &response)
        : AkNoticeQueueWait(&notices, INFINITE, &notice);
    return status == AK_STATUS_NOT_FOUND ? 0 : 1;
}

int main(void)
{
    AK_RESPONSE item = {0}, result;
    AK_SESSION_NOTICE notice = {0}, received;
    HANDLE threads[8];
    UINT64 queued, dropped;
    UINT32 i;

    AkQueueInitialize(&responses.State);
    AkQueueInitialize(&notices.State);
    CHECK(AkResponseQueueWait(&responses, 0, &result) == AK_STATUS_TIMEOUT);
    CHECK(AkNoticeQueueWait(&notices, 5, &received) == AK_STATUS_TIMEOUT);
    for (i = 0; i < AK_QUEUE_CAPACITY; ++i) {
        item.ClientToken = i;
        CHECK(AkResponseQueuePush(&responses, &item) == AK_STATUS_SUCCESS);
    }
    CHECK(AkResponseQueuePush(&responses, &item) == AK_STATUS_INSUFFICIENT_RESOURCES);
    AkQueueStats(&responses.State, &queued, &dropped);
    CHECK(queued == AK_QUEUE_CAPACITY && dropped == 1);
    for (i = 0; i < 2 * AK_QUEUE_CAPACITY; ++i) {
        CHECK(AkResponseQueueWait(&responses, 0, &result) == AK_STATUS_SUCCESS);
        CHECK(result.ClientToken == i);
        if (i < AK_QUEUE_CAPACITY) {
            item.ClientToken = i + AK_QUEUE_CAPACITY;
            CHECK(AkResponseQueuePush(&responses, &item) == AK_STATUS_SUCCESS);
        }
    }
    for (i = 0; i < ARRAYSIZE(threads); ++i) {
        void* queue = (i % 2) ? (void*)&responses : (void*)&notices;
        threads[i] = CreateThread(NULL, 0, WaitForClose, queue, 0, NULL);
        CHECK(threads[i] != NULL);
    }
    while (AkAtomicRead(&ready) != ARRAYSIZE(threads)) SwitchToThread();
    AkQueueClose(&responses.State);
    AkQueueClose(&notices.State);
    CHECK(WaitForMultipleObjects(ARRAYSIZE(threads), threads, TRUE, 3000) == WAIT_OBJECT_0);
    for (i = 0; i < ARRAYSIZE(threads); ++i) {
        DWORD code;
        CHECK(GetExitCodeThread(threads[i], &code) && code == 0);
        CloseHandle(threads[i]);
    }
    {
        AK_NOTICE_QUEUE pending = {0};
        AkQueueInitialize(&pending.State);
        notice.Type = AkSessionNoticeBroken;
        notice.Status = AK_STATUS_DEVICE_NOT_READY;
        CHECK(AkNoticeQueuePush(&pending, &notice) == AK_STATUS_SUCCESS);
        AkQueueClose(&pending.State);
        CHECK(AkNoticeQueueWait(&pending, INFINITE, &received) == AK_STATUS_SUCCESS);
        CHECK(received.Type == notice.Type && received.Status == notice.Status);
        CHECK(AkNoticeQueueWait(&pending, 0, &received) == AK_STATUS_NOT_FOUND);
    }
    return 0;
}
