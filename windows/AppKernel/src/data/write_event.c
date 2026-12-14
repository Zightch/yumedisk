#include "data/write_event.h"

/*
 * 写事件在 staging 期间的唯一记录。成败不在宿主侧计算：驱动的 closed 带着
 * 该事件的 Status 到达，宿主只按它提交或回滚 staging。
 *
 * Failed/Status 只记本盘已经确定的分片失败，用来不再 stage 该事件后续到达的
 * 分片；它不是终态，事件仍然等驱动的 closed 收口。
 */
struct AK_WRITE_EVENT {
    UINT64 EventId;
    AK_STATUS Status;
    BOOLEAN Failed;
    struct AK_WRITE_EVENT* Next;
};

static AK_WRITE_EVENT* AkWriteEventFindLocked(
    AK_DISK* disk,
    UINT64 event_id)
{
    AK_WRITE_EVENT* event;

    for (event = disk->WriteEvents; event != NULL; event = event->Next) {
        if (event->EventId == event_id) {
            return event;
        }
    }
    return NULL;
}

static void AkWriteEventFree(
    AK_WRITE_EVENT* event)
{
    if (event == NULL) {
        return;
    }
    AkFree(event);
}

/* Runs the host callback outside the lock. */
static void AkWriteEventNotify(
    AK_DISK* disk,
    UINT64 event_id,
    AK_STATUS status)
{
    if (disk->Ops.write_event_finished != NULL) {
        disk->Ops.write_event_finished(disk->DiskCtx, event_id, status);
    }
}

/*
 * 认领一条分片进入 staging。TRUE 表示调用方可以 stage；FALSE 表示只回
 * `*out_status` 的失败 ack、不 stage。
 *
 * 事件已经失败时拒绝后续分片；不存在记录时先分配再挂上。分配失败只让本分片
 * 失败，不建盘级粘滞状态：该事件由驱动按失败 SRB 的 closed 收口，找不到记录
 * 的 closed 记一次协议错误即可。
 */
BOOLEAN
AkWriteEventBegin(
    _Inout_ AK_DISK* disk,
    _In_ const YUMEDISK_WRITE_SLOT_HEADER* header,
    _Out_ AK_STATUS* out_status)
{
    AK_WRITE_EVENT* event;
    AK_WRITE_EVENT* candidate;

    *out_status = AK_STATUS_SUCCESS;

    AcquireSRWLockExclusive(&disk->WriteEventLock);
    event = AkWriteEventFindLocked(disk, header->EventId);
    if (event != NULL) {
        BOOLEAN failed = event->Failed;

        if (failed) {
            *out_status = event->Status;
        }
        ReleaseSRWLockExclusive(&disk->WriteEventLock);
        return (BOOLEAN)!failed;
    }
    ReleaseSRWLockExclusive(&disk->WriteEventLock);

    candidate = (AK_WRITE_EVENT*)AkAllocZero(sizeof(*candidate));
    if (candidate == NULL) {
        *out_status = AK_STATUS_INSUFFICIENT_RESOURCES;
        return FALSE;
    }
    candidate->EventId = header->EventId;

    AcquireSRWLockExclusive(&disk->WriteEventLock);
    event = AkWriteEventFindLocked(disk, header->EventId);
    if (event != NULL) {
        BOOLEAN failed = event->Failed;
        AK_STATUS status = event->Status;

        ReleaseSRWLockExclusive(&disk->WriteEventLock);
        AkWriteEventFree(candidate);
        if (failed) {
            *out_status = status;
            return FALSE;
        }
        return TRUE;
    }

    candidate->Next = disk->WriteEvents;
    disk->WriteEvents = candidate;
    ReleaseSRWLockExclusive(&disk->WriteEventLock);
    return TRUE;
}

/* 记下本盘已经确定的分片失败；事件仍然等驱动的 closed 收口。 */
void
AkWriteEventEnd(
    _Inout_ AK_DISK* disk,
    _In_ const YUMEDISK_WRITE_SLOT_HEADER* header,
    _In_ AK_STATUS fragment_status)
{
    AK_WRITE_EVENT* event;

    if (fragment_status == AK_STATUS_SUCCESS) {
        return;
    }

    AcquireSRWLockExclusive(&disk->WriteEventLock);
    event = AkWriteEventFindLocked(disk, header->EventId);
    if ((event != NULL) && !event->Failed) {
        event->Failed = TRUE;
        event->Status = fragment_status;
    }
    ReleaseSRWLockExclusive(&disk->WriteEventLock);
}

/*
 * 驱动的终态。closed 是写事件 staging 收口的唯一来源：在这里按 Status 提交
 * 或回滚整笔 staging，并把记录摘掉，保证同一事件只收口一次。回调在锁外执行。
 * 找不到记录时不回调、不崩，只记协议错误。
 */
void
AkWriteEventClosed(
    _Inout_ AK_DISK* disk,
    _In_ UINT64 event_id,
    _In_ LONG status)
{
    AK_WRITE_EVENT* event;
    AK_STATUS notify_status;

    if (event_id == 0ull) {
        return;
    }

    AcquireSRWLockExclusive(&disk->WriteEventLock);
    {
        AK_WRITE_EVENT** link = &disk->WriteEvents;

        event = NULL;
        while (*link != NULL) {
            if ((*link)->EventId != event_id) {
                link = &(*link)->Next;
                continue;
            }
            event = *link;
            *link = event->Next;
            break;
        }
    }
    ReleaseSRWLockExclusive(&disk->WriteEventLock);

    if (event == NULL) {
        /* 该事件从未 stage 过，或已经收口：不重复回调。 */
        AkDiskRecordProtocolFailure(disk, AK_STATUS_INVALID_PARAMETER);
        return;
    }
    AkWriteEventFree(event);

    notify_status = (status == 0)
        ? AK_STATUS_SUCCESS
        : (AK_STATUS)status;
    AkWriteEventNotify(disk, event_id, notify_status);
}

/*
 * Removal/close: the driver stops sending data-plane commands and the host
 * learns about it through DeviceRemoved/close, so no per-event terminal
 * callback is guaranteed here. The records are simply released; staging is
 * discarded with the rest of the disk.
 */
void
AkWriteEventsFinishAll(
    _Inout_ AK_DISK* disk,
    _In_ AK_STATUS status)
{
    AK_WRITE_EVENT* event;

    (void)status;

    if (disk == NULL) {
        return;
    }

    AcquireSRWLockExclusive(&disk->WriteEventLock);
    event = disk->WriteEvents;
    disk->WriteEvents = NULL;
    ReleaseSRWLockExclusive(&disk->WriteEventLock);

    while (event != NULL) {
        AK_WRITE_EVENT* next = event->Next;

        AkWriteEventFree(event);
        event = next;
    }
}

void
AkWriteEventsDestroy(
    _Inout_ AK_DISK* disk)
{
    AkWriteEventsFinishAll(disk, AK_STATUS_CANCELLED);
}
