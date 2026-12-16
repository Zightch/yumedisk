#include "data/write_event.h"

struct AK_WRITE_EVENT {
    UINT64 EventId;
    AK_WRITE_EVENT* Next;
    volatile LONG References; /* 表持一份，每个已准入的分片各持一份。 */
    volatile AK_STATUS FirstFailure;
    BOOLEAN Closed;          /* 终态已到，正在等待最后一个分片。 */
    AK_STATUS FinalStatus;    /* 仅由 Closed 写入，随后释放表引用。 */
};

static AK_WRITE_EVENT** AkWriteEventLinkLocked(AK_DISK* disk, UINT64 event_id)
{
    AK_WRITE_EVENT** link = &disk->WriteEvents;
    while (*link != NULL && (*link)->EventId != event_id) {
        link = &(*link)->Next;
    }
    return link;
}

/* 已收口事件的墓碑：closed 之后同一 EventId 的分片只可能是晚到分片。 */
static BOOLEAN AkWriteEventIsClosedLocked(
    _In_ const AK_DISK* disk,
    _In_ UINT64 event_id)
{
    UINT32 index;

    for (index = 0; index < disk->WriteClosedIdCount; ++index) {
        if (disk->WriteClosedIds[index] == event_id) {
            return TRUE;
        }
    }
    return FALSE;
}

static void AkWriteEventTombstoneLocked(
    _Inout_ AK_DISK* disk,
    _In_ UINT64 event_id)
{
    disk->WriteClosedIds[disk->WriteClosedIdNext] = event_id;
    disk->WriteClosedIdNext =
        (disk->WriteClosedIdNext + 1u) % AK_WRITE_EVENT_TOMBSTONE_MAX;
    if (disk->WriteClosedIdCount < AK_WRITE_EVENT_TOMBSTONE_MAX) {
        disk->WriteClosedIdCount += 1u;
    }
}

/* 仍有分片时保留表项，防止其他事件覆盖环形墓碑后重新准入。 */
static void AkWriteEventDetachLocked(AK_DISK* disk, AK_WRITE_EVENT** link)
{
    AK_WRITE_EVENT* event = *link;
    *link = event->Next;
    AkWriteEventTombstoneLocked(disk, event->EventId);
}

static void AkWriteEventNotify(AK_DISK* disk, AK_WRITE_EVENT* event)
{
    AkDiskGateEnterMustRun(disk);
    disk->Ops.write_event_finished(disk->DiskCtx, event->EventId, event->FinalStatus);
    AkDiskGateLeave(disk);
    AkFree(event);
}

/* 在表锁下同时检查首错和墓碑，准入后用引用保活到 End。 */
static BOOLEAN AkWriteEventTryBeginLocked(AK_DISK* disk, UINT64 event_id,
    AK_WRITE_EVENT** out_event, AK_STATUS* status)
{
    AK_WRITE_EVENT* event = *AkWriteEventLinkLocked(disk, event_id);
    if (event != NULL) {
        *status = event->Closed ? AK_STATUS_CANCELLED : AkAtomicRead(&event->FirstFailure);
        if (*status == AK_STATUS_SUCCESS) {
            (void)InterlockedIncrement(&event->References);
            *out_event = event;
        }
        return TRUE;
    }
    if (AkWriteEventIsClosedLocked(disk, event_id)) {
        *status = AK_STATUS_CANCELLED;
        return TRUE;
    }
    return FALSE;
}

AK_STATUS AkWriteEventBegin(AK_DISK* disk, UINT64 event_id, AK_WRITE_EVENT** out_event)
{
    AK_WRITE_EVENT* candidate;
    BOOLEAN found;
    AK_STATUS status;

    *out_event = NULL;
    AcquireSRWLockShared(&disk->WriteEventLock);
    found = AkWriteEventTryBeginLocked(disk, event_id, out_event, &status);
    ReleaseSRWLockShared(&disk->WriteEventLock);
    if (found) return status;

    candidate = (AK_WRITE_EVENT*)AkAllocZero(sizeof(*candidate));
    if (candidate == NULL) return AK_STATUS_INSUFFICIENT_RESOURCES;
    candidate->EventId = event_id;
    candidate->References = 2; /* 表和首个分片 */

    /* 分配期间其他 worker 可能创建或关闭同一事件，重新加锁后再查。 */
    AcquireSRWLockExclusive(&disk->WriteEventLock);
    found = AkWriteEventTryBeginLocked(disk, event_id, out_event, &status);
    if (!found) {
        candidate->Next = disk->WriteEvents;
        disk->WriteEvents = candidate;
        *out_event = candidate;
        status = AK_STATUS_SUCCESS;
    }
    ReleaseSRWLockExclusive(&disk->WriteEventLock);
    if (found) AkFree(candidate);
    return status;
}

void AkWriteEventEnd(AK_DISK* disk, AK_WRITE_EVENT* event, AK_STATUS status)
{
    if (status != AK_STATUS_SUCCESS) {
        (void)AkAtomicCas(&event->FirstFailure, status, AK_STATUS_SUCCESS);
    }
    /* 正常完成时表仍持有引用，分片无需再取锁。失败终态先到时才由这里摘链。 */
    if (InterlockedDecrement(&event->References) == 0) {
        AcquireSRWLockExclusive(&disk->WriteEventLock);
        AkWriteEventDetachLocked(disk, AkWriteEventLinkLocked(disk, event->EventId));
        ReleaseSRWLockExclusive(&disk->WriteEventLock);
        AkWriteEventNotify(disk, event);
    }
}

/* 无效槽没有分片引用。只标记已经存在的事件。 */
void AkWriteEventReject(AK_DISK* disk, UINT64 event_id, AK_STATUS status)
{
    AK_WRITE_EVENT* event;
    AcquireSRWLockShared(&disk->WriteEventLock);
    event = *AkWriteEventLinkLocked(disk, event_id);
    if (event != NULL) {
        (void)AkAtomicCas(&event->FirstFailure, status, AK_STATUS_SUCCESS);
    }
    ReleaseSRWLockShared(&disk->WriteEventLock);
}

void AkWriteEventClosed(AK_DISK* disk, UINT64 event_id, AK_STATUS status)
{
    AK_WRITE_EVENT** link;
    AK_WRITE_EVENT* event;
    BOOLEAN notify = FALSE;
    BOOLEAN unknown = FALSE;
    if (event_id == 0) return;

    AcquireSRWLockExclusive(&disk->WriteEventLock);
    link = AkWriteEventLinkLocked(disk, event_id);
    event = *link;
    if (event != NULL) {
        if (!event->Closed) {
            event->Closed = TRUE;
            event->FinalStatus = status;
            notify = InterlockedDecrement(&event->References) == 0;
            if (notify) AkWriteEventDetachLocked(disk, link);
        }
    } else if (!AkWriteEventIsClosedLocked(disk, event_id)) {
        /* 失败终态也可能早于首个槽。保留诊断，防止晚到分片重新开启 staging。 */
        AkWriteEventTombstoneLocked(disk, event_id);
        unknown = TRUE;
    }
    ReleaseSRWLockExclusive(&disk->WriteEventLock);

    if (notify) {
        AkWriteEventNotify(disk, event);
    } else if (unknown) {
        AkDiskRecordProtocolFailure(disk, AK_STATUS_INVALID_PARAMETER);
    }
}

/* 仅在所有写 worker 退出后调用。表里剩下的都是没有收到 Closed 的记录。 */
void AkWriteEventsDiscard(AK_DISK* disk)
{
    while (disk->WriteEvents != NULL) {
        AK_WRITE_EVENT* event = disk->WriteEvents;
        disk->WriteEvents = event->Next;
        AkFree(event);
    }
}
