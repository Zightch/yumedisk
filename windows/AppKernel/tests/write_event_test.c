#include "data/write_event.h"

#include <stdio.h>
#include <string.h>

typedef struct TEST_HOST {
    AK_DISK* Disk;
    UINT32 Active;
    UINT32 Calls;
    UINT64 EventId;
    AK_STATUS Status;
} TEST_HOST;

static UINT32 g_ProtocolFailures;

/* 本测试使用真实回调闸门，错误计数由测试记录。 */
void AkDiskRecordProtocolFailure(
    AK_DISK* disk,
    AK_STATUS status)
{
    (void)disk;
    (void)status;
    g_ProtocolFailures += 1u;
}

static VOID AK_CALL TestWriteEventFinished(
    void* disk_ctx,
    UINT64 event_id,
    AK_STATUS status)
{
    TEST_HOST* host = (TEST_HOST*)disk_ctx;

    host->Active = AkDiskGateActive(host->Disk);
    host->Calls += 1u;
    host->EventId = event_id;
    host->Status = status;
}

static void TestDiskInit(
    AK_DISK* disk,
    TEST_HOST* host)
{
    memset(disk, 0, sizeof(*disk));
    memset(host, 0, sizeof(*host));
    AkDiskGateInitialize(disk);
    host->Disk = disk;
    InitializeSRWLock(&disk->WriteEventLock);
    disk->Ops.write_event_finished = TestWriteEventFinished;
    disk->DiskCtx = host;
}

#define CHECK(condition)                                                    \
    do {                                                                    \
        if (!(condition)) {                                                 \
            fprintf(stderr,                                                 \
                    "FAIL %s:%d: %s\n",                                     \
                    __FILE__,                                               \
                    __LINE__,                                               \
                    #condition);                                            \
            return 1;                                                       \
        }                                                                   \
    } while (0)

static int TestClosedDecidesSuccess(void)
{
    AK_DISK disk;
    TEST_HOST host;
    AK_WRITE_EVENT *first, *second;
    TestDiskInit(&disk, &host);
    CHECK(AkWriteEventBegin(&disk, 7, &first) == AK_STATUS_SUCCESS);
    CHECK(AkWriteEventBegin(&disk, 7, &second) == AK_STATUS_SUCCESS);
    CHECK(first == second);
    AkWriteEventEnd(&disk, second, AK_STATUS_SUCCESS);
    AkWriteEventEnd(&disk, first, AK_STATUS_SUCCESS);
    CHECK(host.Calls == 0);
    AkWriteEventClosed(&disk, 7, AK_STATUS_SUCCESS);
    CHECK(host.Calls == 1 && host.Status == AK_STATUS_SUCCESS && host.EventId == 7);
    CHECK(host.Active == 1 && AkDiskGateActive(&disk) == 0 && !disk.WriteEvents);
    return 0;
}

static int TestFirstFailure(void)
{
    AK_DISK disk;
    TEST_HOST host;
    AK_WRITE_EVENT *first, *second, *late;
    TestDiskInit(&disk, &host);
    CHECK(AkWriteEventBegin(&disk, 9, &first) == AK_STATUS_SUCCESS);
    CHECK(AkWriteEventBegin(&disk, 9, &second) == AK_STATUS_SUCCESS);
    AkWriteEventEnd(&disk, first, AK_STATUS_UNSUCCESSFUL);
    AkWriteEventEnd(&disk, second, AK_STATUS_CANCELLED);
    CHECK(AkWriteEventBegin(&disk, 9, &late) == AK_STATUS_UNSUCCESSFUL && !late);
    CHECK(!host.Calls);
    AkWriteEventClosed(&disk, 9, AK_STATUS_CANCELLED);
    CHECK(host.Calls == 1 && host.Status == AK_STATUS_CANCELLED);
    return 0;
}

static int TestCloseBeforeFirstSlot(void)
{
    AK_DISK disk;
    TEST_HOST host;
    AK_WRITE_EVENT* late;
    UINT32 failures = g_ProtocolFailures;
    TestDiskInit(&disk, &host);
    AkWriteEventClosed(&disk, 12345, AK_STATUS_CANCELLED);
    AkWriteEventClosed(&disk, 12345, AK_STATUS_CANCELLED);
    CHECK(g_ProtocolFailures == failures + 1);
    CHECK(AkWriteEventBegin(&disk, 12345, &late) == AK_STATUS_CANCELLED && !late);
    CHECK(!host.Calls && !disk.WriteEvents);
    return 0;
}

static int TestDiscard(void)
{
    AK_DISK disk;
    TEST_HOST host;
    AK_WRITE_EVENT *event, *late;
    TestDiskInit(&disk, &host);
    CHECK(AkWriteEventBegin(&disk, 11, &event) == AK_STATUS_SUCCESS);
    AkWriteEventReject(&disk, 11, AK_STATUS_INVALID_PARAMETER);
    CHECK(AkWriteEventBegin(&disk, 11, &late) == AK_STATUS_INVALID_PARAMETER && !late);
    AkWriteEventEnd(&disk, event, AK_STATUS_SUCCESS);
    AkWriteEventsDiscard(&disk);
    CHECK(!host.Calls && !disk.WriteEvents);
    return 0;
}

/* 两个 worker 仍在处理分片。终态不得越过任一个分片，也不能重复交付。 */
static int TestCloseDuringStage(void)
{
    AK_DISK disk;
    TEST_HOST host;
    AK_WRITE_EVENT *first, *second, *late;
    UINT32 failures = g_ProtocolFailures;
    TestDiskInit(&disk, &host);
    CHECK(AkWriteEventBegin(&disk, 31, &first) == AK_STATUS_SUCCESS);
    CHECK(AkWriteEventBegin(&disk, 31, &second) == AK_STATUS_SUCCESS);
    AkWriteEventClosed(&disk, 31, AK_STATUS_CANCELLED);
    CHECK(!host.Calls);
    /* 另一个 worker 连续完成一整圈事件，不能把仍在 stage 的 31 重新放行。 */
    for (UINT32 i = 0; i < AK_WRITE_EVENT_TOMBSTONE_MAX; ++i) {
        AK_WRITE_EVENT* other;
        CHECK(AkWriteEventBegin(&disk, 100 + i, &other) == AK_STATUS_SUCCESS);
        AkWriteEventEnd(&disk, other, AK_STATUS_SUCCESS);
        AkWriteEventClosed(&disk, 100 + i, AK_STATUS_SUCCESS);
    }
    CHECK(host.Calls == AK_WRITE_EVENT_TOMBSTONE_MAX);
    host.Calls = 0;
    CHECK(AkWriteEventBegin(&disk, 31, &late) == AK_STATUS_CANCELLED && !late);
    AkWriteEventEnd(&disk, second, AK_STATUS_UNSUCCESSFUL);
    AkWriteEventClosed(&disk, 31, AK_STATUS_SUCCESS);
    CHECK(!host.Calls);
    AkWriteEventEnd(&disk, first, AK_STATUS_SUCCESS);
    CHECK(host.Calls == 1 && host.Status == AK_STATUS_CANCELLED);
    AkWriteEventClosed(&disk, 31, AK_STATUS_CANCELLED);
    CHECK(host.Calls == 1 && g_ProtocolFailures == failures);
    CHECK(host.Active == 1 && AkDiskGateActive(&disk) == 0);
    return 0;
}

typedef struct {
    AK_DISK* Disk;
    AK_WRITE_EVENT* Event;
    HANDLE Start;
} FRAGMENT;

static DWORD WINAPI EndFragment(void* ctx)
{
    FRAGMENT* fragment = ctx;
    WaitForSingleObject(fragment->Start, INFINITE);
    AkWriteEventEnd(fragment->Disk, fragment->Event, AK_STATUS_SUCCESS);
    return 0;
}

static int TestLastReleaseRace(void)
{
    AK_DISK disk;
    TEST_HOST host;
    FRAGMENT fragments[8];
    HANDLE threads[8];
    HANDLE start = AkCreateManualEvent();
    UINT32 i;
    CHECK(start != NULL);
    TestDiskInit(&disk, &host);
    for (i = 0; i < ARRAYSIZE(threads); ++i) {
        fragments[i].Disk = &disk;
        fragments[i].Start = start;
        CHECK(AkWriteEventBegin(&disk, 42, &fragments[i].Event) == AK_STATUS_SUCCESS);
        threads[i] = AkStartThread(EndFragment, &fragments[i]);
        CHECK(threads[i] != NULL);
    }
    CHECK(SetEvent(start));
    AkWriteEventClosed(&disk, 42, AK_STATUS_CANCELLED);
    for (i = 0; i < ARRAYSIZE(threads); ++i) AkJoinThread(&threads[i]);
    CloseHandle(start);
    CHECK(!disk.WriteEvents && host.Calls == 1 && host.Status == AK_STATUS_CANCELLED);
    CHECK(host.EventId == 42 && !AkDiskGateActive(&disk));
    return 0;
}

int main(void)
{
    return TestClosedDecidesSuccess() || TestFirstFailure() || TestCloseBeforeFirstSlot() ||
        TestDiscard() || TestCloseDuringStage() || TestLastReleaseRace();
}
