#include "data/write_event.h"

#include <stdio.h>
#include <string.h>

typedef struct TEST_HOST {
    UINT32 Calls;
    UINT64 EventId;
    AK_STATUS Status;
} TEST_HOST;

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

/* Fragments arrive out of order; the event finishes once, on the last seq. */
static int TestOutOfOrderSuccess(void)
{
    AK_DISK disk;
    TEST_HOST host;
    YUMEDISK_WRITE_SLOT_HEADER header;
    AK_STATUS status;
    BOOLEAN protocol_error;
    BOOLEAN event_failed;

    TestDiskInit(&disk, &host);

    header = TestHeader(7u, 1u, 2u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == TRUE);
    header = TestHeader(7u, 0u, 2u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == TRUE);

    header = TestHeader(7u, 1u, 2u);
    AkWriteEventEnd(&disk, &header, AK_STATUS_SUCCESS);
    CHECK(host.Calls == 0u);

    header = TestHeader(7u, 0u, 2u);
    AkWriteEventEnd(&disk, &header, AK_STATUS_SUCCESS);
    CHECK(host.Calls == 1u);
    CHECK(host.EventId == 7u);
    CHECK(host.Status == AK_STATUS_SUCCESS);

    AkWriteEventsDestroy(&disk);
    return 0;
}

/* One failed seq is the event's terminal state immediately; later fragments of
   the same EventId only get the failure ack and add no callback. */
static int TestFailureIsImmediate(void)
{
    AK_DISK disk;
    TEST_HOST host;
    YUMEDISK_WRITE_SLOT_HEADER header;
    AK_STATUS status;
    BOOLEAN protocol_error;
    BOOLEAN event_failed;

    TestDiskInit(&disk, &host);

    header = TestHeader(9u, 0u, 3u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == TRUE);
    AkWriteEventEnd(&disk, &header, AK_STATUS_UNSUCCESSFUL);
    CHECK(host.Calls == 1u);
    CHECK(host.Status == AK_STATUS_UNSUCCESSFUL);

    header = TestHeader(9u, 2u, 3u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == FALSE);
    CHECK(status == AK_STATUS_UNSUCCESSFUL);
    CHECK(event_failed == TRUE);
    CHECK(host.Calls == 1u);

    /* The record lives until the driver confirms the EventId. */
    {
        UINT64 confirmed = 9u;

        AkWriteEventConfirm(&disk, &confirmed, 1u);
    }

    /* Confirmed EventIds never open a second tracker or stage again. */
    header = TestHeader(9u, 1u, 3u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == FALSE);
    CHECK(status == AK_STATUS_CANCELLED);
    CHECK(protocol_error == TRUE);
    CHECK(host.Calls == 1u);

    AkWriteEventsDestroy(&disk);
    return 0;
}

/* A failure stays open while a fragment is inside stage_write; the last End
   callback decides the terminal callback. */
static int TestFailureWaitsForInFlight(void)
{
    AK_DISK disk;
    TEST_HOST host;
    YUMEDISK_WRITE_SLOT_HEADER header;
    AK_STATUS status;
    BOOLEAN protocol_error;
    BOOLEAN event_failed;

    TestDiskInit(&disk, &host);

    header = TestHeader(10u, 0u, 2u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == TRUE);
    header = TestHeader(10u, 1u, 2u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == TRUE);

    AkWriteEventEnd(&disk, &header, AK_STATUS_UNSUCCESSFUL);
    CHECK(host.Calls == 0u);

    /* A late fragment while the event is still in flight: failure ack only. */
    header = TestHeader(10u, 0u, 2u);
    AkWriteEventEnd(&disk, &header, AK_STATUS_SUCCESS);
    CHECK(host.Calls == 1u);
    CHECK(host.Status == AK_STATUS_UNSUCCESSFUL);

    AkWriteEventsDestroy(&disk);
    return 0;
}

/* A gone ack fails a tracked event and terminates it as soon as nothing is in
   flight; remaining seq never have to arrive. */
static int TestGoneTerminatesImmediately(void)
{
    AK_DISK disk;
    TEST_HOST host;
    YUMEDISK_WRITE_SLOT_HEADER header;
    AK_STATUS status;
    BOOLEAN protocol_error;
    BOOLEAN event_failed;

    TestDiskInit(&disk, &host);

    header = TestHeader(11u, 0u, 2u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == TRUE);
    AkWriteEventEnd(&disk, &header, AK_STATUS_SUCCESS);
    CHECK(host.Calls == 0u);

    AkWriteEventFinishById(&disk, 11u, AK_STATUS_CANCELLED);
    CHECK(host.Calls == 1u);
    CHECK(host.Status == AK_STATUS_CANCELLED);

    header = TestHeader(11u, 1u, 2u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == FALSE);
    CHECK(status == AK_STATUS_CANCELLED);
    CHECK(event_failed == TRUE);
    CHECK(host.Calls == 1u);

    AkWriteEventsDestroy(&disk);
    return 0;
}

/* An EventId that was never tracked has no staging and gets no callback. */
static int TestGoneUntrackedIsIgnored(void)
{
    AK_DISK disk;
    TEST_HOST host;

    TestDiskInit(&disk, &host);

    AkWriteEventFinishById(&disk, 12345u, AK_STATUS_CANCELLED);
    CHECK(host.Calls == 0u);

    AkWriteEventsDestroy(&disk);
    return 0;
}

/* A duplicate seq is rejected while the event is tracked and does not move
   the event towards completion. */
static int TestDuplicateSeq(void)
{
    AK_DISK disk;
    TEST_HOST host;
    YUMEDISK_WRITE_SLOT_HEADER header;
    AK_STATUS status;
    BOOLEAN protocol_error;
    BOOLEAN event_failed;

    TestDiskInit(&disk, &host);

    header = TestHeader(13u, 0u, 2u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == TRUE);

    header = TestHeader(13u, 0u, 2u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == FALSE);
    CHECK(status == AK_STATUS_CANCELLED);
    CHECK(event_failed == FALSE);

    header = TestHeader(13u, 0u, 2u);
    AkWriteEventEnd(&disk, &header, AK_STATUS_SUCCESS);
    CHECK(host.Calls == 0u);

    header = TestHeader(13u, 1u, 2u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == TRUE);
    AkWriteEventEnd(&disk, &header, AK_STATUS_SUCCESS);
    CHECK(host.Calls == 1u);
    CHECK(host.Status == AK_STATUS_SUCCESS);

    AkWriteEventsDestroy(&disk);
    return 0;
}

/* A single-seq failure has no missing seq and finishes immediately. */
static int TestSingleSeqFailure(void)
{
    AK_DISK disk;
    TEST_HOST host;
    YUMEDISK_WRITE_SLOT_HEADER header;
    AK_STATUS status;
    BOOLEAN protocol_error;
    BOOLEAN event_failed;

    TestDiskInit(&disk, &host);

    header = TestHeader(15u, 0u, 1u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == TRUE);
    AkWriteEventEnd(&disk, &header, AK_STATUS_INVALID_PARAMETER);
    CHECK(host.Calls == 1u);
    CHECK(host.Status == AK_STATUS_INVALID_PARAMETER);

    AkWriteEventsDestroy(&disk);
    return 0;
}

/* A header whose TotalSeq disagrees fails the event and makes every later
   fragment of it a failure ack; the terminal callback runs once. */
static int TestTotalSeqMismatch(void)
{
    AK_DISK disk;
    TEST_HOST host;
    YUMEDISK_WRITE_SLOT_HEADER header;
    AK_STATUS status;
    BOOLEAN protocol_error;
    BOOLEAN event_failed;

    TestDiskInit(&disk, &host);

    header = TestHeader(17u, 0u, 2u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == TRUE);
    AkWriteEventEnd(&disk, &header, AK_STATUS_SUCCESS);
    CHECK(host.Calls == 0u);

    header = TestHeader(17u, 1u, 3u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == FALSE);
    CHECK(status == AK_STATUS_INVALID_PARAMETER);
    CHECK(protocol_error == TRUE);
    CHECK(event_failed == TRUE);
    CHECK(host.Calls == 1u);
    CHECK(host.Status == AK_STATUS_INVALID_PARAMETER);

    header = TestHeader(17u, 1u, 2u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == FALSE);
    CHECK(status == AK_STATUS_INVALID_PARAMETER);
    CHECK(host.Calls == 1u);

    AkWriteEventsDestroy(&disk);
    return 0;
}

/* Zero or over-limit TotalSeq is rejected with INVALID_PARAMETER and reports
   the event exactly once; confirmation releases the record. */
static int TestInvalidTotalSeqReportedOnce(void)
{
    AK_DISK disk;
    TEST_HOST host;
    YUMEDISK_WRITE_SLOT_HEADER header;
    AK_STATUS status;
    BOOLEAN protocol_error;
    BOOLEAN event_failed;
    UINT64 confirmed[2];

    TestDiskInit(&disk, &host);

    header = TestHeader(19u, 0u, 0u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == FALSE);
    CHECK(status == AK_STATUS_INVALID_PARAMETER);
    CHECK(protocol_error == TRUE);
    CHECK(host.Calls == 1u);
    CHECK(host.EventId == 19u);
    CHECK(host.Status == AK_STATUS_INVALID_PARAMETER);

    header = TestHeader(19u, 1u, 0u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == FALSE);
    CHECK(status == AK_STATUS_INVALID_PARAMETER);
    CHECK(host.Calls == 1u);

    header = TestHeader(21u, 0u, 4097u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == FALSE);
    CHECK(status == AK_STATUS_INVALID_PARAMETER);
    CHECK(host.Calls == 2u);
    CHECK(host.EventId == 21u);

    header = TestHeader(21u, 1u, 4097u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == FALSE);
    CHECK(status == AK_STATUS_INVALID_PARAMETER);
    CHECK(host.Calls == 2u);

    /* Teardown must not report a rejected event a second time. */
    AkWriteEventsFinishAll(&disk, AK_STATUS_CANCELLED);
    CHECK(host.Calls == 2u);

    AkWriteEventsDestroy(&disk);

    /* The same, but the driver confirms first: still no second callback. */
    TestDiskInit(&disk, &host);
    header = TestHeader(20u, 0u, 0u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == FALSE);
    CHECK(host.Calls == 1u);
    confirmed[0] = 20u;
    AkWriteEventConfirm(&disk, confirmed, 1u);
    header = TestHeader(20u, 0u, 0u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == FALSE);
    CHECK(status == AK_STATUS_INVALID_PARAMETER);
    CHECK(protocol_error == TRUE);
    CHECK(host.Calls == 1u);
    AkWriteEventsDestroy(&disk);
    return 0;
}

/* The upper bound itself is a valid event. */
static int TestMaxTotalSeqAccepted(void)
{
    AK_DISK disk;
    TEST_HOST host;
    YUMEDISK_WRITE_SLOT_HEADER header;
    AK_STATUS status;
    BOOLEAN protocol_error;
    BOOLEAN event_failed;

    TestDiskInit(&disk, &host);

    header = TestHeader(23u, 0u, 4096u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == TRUE);
    AkWriteEventEnd(&disk, &header, AK_STATUS_SUCCESS);
    CHECK(host.Calls == 0u);

    /* Removal/close releases records without per-event callbacks. */
    AkWriteEventsFinishAll(&disk, AK_STATUS_CANCELLED);
    CHECK(host.Calls == 0u);

    AkWriteEventsDestroy(&disk);
    return 0;
}

/* A header rejected before Begin reports once; a repeat and teardown do not
   report again. */
static int TestRejectByIdReportedOnce(void)
{
    AK_DISK disk;
    TEST_HOST host;

    TestDiskInit(&disk, &host);

    AkWriteEventRejectById(&disk, 25u);
    CHECK(host.Calls == 1u);
    CHECK(host.EventId == 25u);
    CHECK(host.Status == AK_STATUS_INVALID_PARAMETER);

    AkWriteEventRejectById(&disk, 25u);
    CHECK(host.Calls == 1u);

    AkWriteEventsFinishAll(&disk, AK_STATUS_CANCELLED);
    CHECK(host.Calls == 1u);

    AkWriteEventsDestroy(&disk);
    return 0;
}

/* A confirmed EventId is stale forever: the disk's high-water mark rejects it
   without a record, so it cannot be staged a second time. */
static int TestConfirmedEventIsStale(void)
{
    AK_DISK disk;
    TEST_HOST host;
    YUMEDISK_WRITE_SLOT_HEADER header;
    AK_STATUS status;
    BOOLEAN protocol_error;
    BOOLEAN event_failed;
    UINT64 confirmed = 27u;

    TestDiskInit(&disk, &host);

    header = TestHeader(27u, 0u, 1u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == TRUE);
    AkWriteEventEnd(&disk, &header, AK_STATUS_SUCCESS);
    CHECK(host.Calls == 1u);

    AkWriteEventConfirm(&disk, &confirmed, 1u);

    header = TestHeader(27u, 0u, 1u);
    CHECK(AkWriteEventBegin(&disk, &header, &status,
                            &protocol_error, &event_failed) == FALSE);
    CHECK(status == AK_STATUS_CANCELLED);
    CHECK(protocol_error == TRUE);
    CHECK(event_failed == TRUE);
    CHECK(host.Calls == 1u);

    AkWriteEventsDestroy(&disk);
    return 0;
}

int main(void)
{
    if (TestOutOfOrderSuccess() != 0) {
        return 1;
    }
    if (TestFailureIsImmediate() != 0) {
        return 1;
    }
    if (TestFailureWaitsForInFlight() != 0) {
        return 1;
    }
    if (TestGoneTerminatesImmediately() != 0) {
        return 1;
    }
    if (TestGoneUntrackedIsIgnored() != 0) {
        return 1;
    }
    if (TestDuplicateSeq() != 0) {
        return 1;
    }
    if (TestSingleSeqFailure() != 0) {
        return 1;
    }
    if (TestTotalSeqMismatch() != 0) {
        return 1;
    }
    if (TestInvalidTotalSeqReportedOnce() != 0) {
        return 1;
    }
    if (TestMaxTotalSeqAccepted() != 0) {
        return 1;
    }
    if (TestRejectByIdReportedOnce() != 0) {
        return 1;
    }
    if (TestConfirmedEventIsStale() != 0) {
        return 1;
    }

    printf("write_event tests passed\n");
    return 0;
}
