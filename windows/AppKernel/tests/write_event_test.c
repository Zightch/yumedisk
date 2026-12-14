#include "data/write_event.h"

#include <stdio.h>
#include <string.h>

typedef struct TEST_HOST {
    UINT32 Calls;
    UINT64 EventId;
    AK_STATUS Status;
} TEST_HOST;

static UINT32 g_ProtocolFailures;

/* write_event.c 只依赖这个记账入口；本测试不链接 disk.c。 */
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
    InitializeSRWLock(&disk->WriteEventLock);
    disk->Ops.write_event_finished = TestWriteEventFinished;
    disk->DiskCtx = host;
}

static YUMEDISK_WRITE_SLOT_HEADER TestHeader(
    UINT64 event_id,
    UINT32 seq,
    UINT32 total)
{
    YUMEDISK_WRITE_SLOT_HEADER header;

    memset(&header, 0, sizeof(header));
    header.EventId = event_id;
    header.Seq = seq;
    header.TotalSeq = total;
    return header;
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

/* 分片乱序到达都进 staging；终态只在驱动的 closed 到达时给一次。 */
static int TestClosedDecidesSuccess(void)
{
    AK_DISK disk;
    TEST_HOST host;
    YUMEDISK_WRITE_SLOT_HEADER header;
    AK_STATUS status;

    TestDiskInit(&disk, &host);

    header = TestHeader(7u, 1u, 2u);
    CHECK(AkWriteEventBegin(&disk, &header, &status) == TRUE);
    header = TestHeader(7u, 0u, 2u);
    CHECK(AkWriteEventBegin(&disk, &header, &status) == TRUE);
    CHECK(host.Calls == 0u);

    AkWriteEventClosed(&disk, 7u, 0);
    CHECK(host.Calls == 1u);
    CHECK(host.EventId == 7u);
    CHECK(host.Status == AK_STATUS_SUCCESS);

    /* 记录已收口：再来一条 closed 不重复回调。 */
    AkWriteEventClosed(&disk, 7u, 0);
    CHECK(host.Calls == 1u);

    AkWriteEventsDestroy(&disk);
    return 0;
}

/* 本盘已知失败后，同事件后续分片只回失败 ack；终态以驱动的 closed 为准。 */
static int TestFailureRejectsLaterFragments(void)
{
    AK_DISK disk;
    TEST_HOST host;
    YUMEDISK_WRITE_SLOT_HEADER header;
    AK_STATUS status;

    TestDiskInit(&disk, &host);

    header = TestHeader(9u, 0u, 3u);
    CHECK(AkWriteEventBegin(&disk, &header, &status) == TRUE);
    AkWriteEventEnd(&disk, &header, AK_STATUS_UNSUCCESSFUL);
    CHECK(host.Calls == 0u);

    header = TestHeader(9u, 2u, 3u);
    CHECK(AkWriteEventBegin(&disk, &header, &status) == FALSE);
    CHECK(status == AK_STATUS_UNSUCCESSFUL);
    CHECK(host.Calls == 0u);

    /* 驱动的终态带自己的状态，宿主只按它回滚。 */
    AkWriteEventClosed(&disk, 9u, (LONG)AK_STATUS_CANCELLED);
    CHECK(host.Calls == 1u);
    CHECK(host.Status == AK_STATUS_CANCELLED);

    AkWriteEventsDestroy(&disk);
    return 0;
}

/* 没有 staging 记录的 closed 只记协议错误：不崩、不回调。 */
static int TestUnknownClosedIsProtocolError(void)
{
    AK_DISK disk;
    TEST_HOST host;
    UINT32 failures;

    TestDiskInit(&disk, &host);
    failures = g_ProtocolFailures;

    AkWriteEventClosed(&disk, 12345u, 0);
    CHECK(host.Calls == 0u);
    CHECK(g_ProtocolFailures == failures + 1u);

    AkWriteEventsDestroy(&disk);
    return 0;
}

/* 移除/关闭直接释放记录，不逐事件回调。 */
static int TestFinishAllSilent(void)
{
    AK_DISK disk;
    TEST_HOST host;
    YUMEDISK_WRITE_SLOT_HEADER header;
    AK_STATUS status;

    TestDiskInit(&disk, &host);

    header = TestHeader(11u, 0u, 1u);
    CHECK(AkWriteEventBegin(&disk, &header, &status) == TRUE);
    AkWriteEventEnd(&disk, &header, AK_STATUS_SUCCESS);

    AkWriteEventsFinishAll(&disk, AK_STATUS_CANCELLED);
    CHECK(host.Calls == 0u);

    AkWriteEventClosed(&disk, 11u, 0);
    CHECK(host.Calls == 0u);

    AkWriteEventsDestroy(&disk);
    return 0;
}

int main(void)
{
    if (TestClosedDecidesSuccess() != 0) {
        return 1;
    }
    if (TestFailureRejectsLaterFragments() != 0) {
        return 1;
    }
    if (TestUnknownClosedIsProtocolError() != 0) {
        return 1;
    }
    if (TestFinishAllSilent() != 0) {
        return 1;
    }

    printf("write_event tests passed\n");
    return 0;
}
