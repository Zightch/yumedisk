#include "disk/disk.h"
#include "event/event.h"
#include "data/write.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d: %s\n", __LINE__, #expr); exit(1); \
} } while (0)

static AK_SESSION session;
static AK_DISK_HANDLE published;
static UINT32 stops, acks, results, removals;
static HANDLE entered, resume, answering, finish_answer;
static enum { Rollback, Publish, Concurrent } scenario;

/* The command result is independent of the host's decision. */
static const struct {
    UINT32 Attempt;
    AK_EVENT_RESULT Decision;
    AK_STATUS Payload, Result;
} cases[] = {
    {2, AkEventHandled,    AK_STATUS_SUCCESS,      AK_STATUS_SUCCESS},
    {3, AkEventHandled,    AK_STATUS_SUCCESS,      AK_STATUS_CANCELLED},
    {4, AkEventNotHandled, AK_STATUS_CANCELLED,    AK_STATUS_SUCCESS},
    {5, AkEventFailed,     AK_STATUS_UNSUCCESSFUL, AK_STATUS_SUCCESS},
    {6, AkEventHandled,    AK_STATUS_SUCCESS,      AK_STATUS_DEVICE_NOT_READY},
    {7, AkEventHandled,    AK_STATUS_SUCCESS,      AK_STATUS_INVALID_PARAMETER},
};
static UINT64 runtime_id;
static DWORD callback_thread;

static void Dispatch(UINT32 handle, UINT32 kind, UINT32 attempt, AK_STATUS status)
{
    YUMEDISK_DISK_EVENT record = {0};
    record.DiskHandle = handle;
    record.EventKind = kind;
    record.Flags = attempt;
    if (kind == YumeDiskDiskEventStopRequest) record.Deadline = MAXULONGLONG;
    record.Status = status;
    AkEventDispatch(&session, &record);
}

/* Inject events after registration but before CREATE_DISK returns. */
AK_STATUS AkProtocolCreateDisk(HANDLE file, UINT64 id, const AK_DISK_PARAMS* params, UINT32 handle)
{
    AK_DISK* disk = AkSessionFindDiskByHandle(&session, handle);
    CHECK(disk && disk->Lifecycle == AkStateStarting && !published);
    CHECK(!disk->StopEvent && !disk->StartEvent && !disk->WriteDrainEvent && !disk->WriteDrainDone);
    CHECK(AkDiskRemove(disk) == AK_STATUS_DEVICE_BUSY);
    AkObjectRelease(&disk->Header);
    if (scenario == Concurrent) return AK_STATUS_SUCCESS;

    Dispatch(handle, 99, 0, AK_STATUS_CANCELLED);
    Dispatch(handle, YumeDiskDiskEventDeviceRemoved, 0, AK_STATUS_SUCCESS);
    Dispatch(handle, YumeDiskDiskEventDeviceRemoved, 0, AK_STATUS_CANCELLED);
    Dispatch(handle, YumeDiskDiskEventStopRequest, 1, AK_STATUS_CANCELLED);
    Dispatch(handle, YumeDiskDiskEventStopRequest, 2, AK_STATUS_SUCCESS);
    Dispatch(handle, YumeDiskDiskEventStopRequest, 2, AK_STATUS_CANCELLED);
    CHECK(!stops && !acks && !removals && !session.Responses.State.Queued);
    return scenario == Rollback ? AK_STATUS_DELETE_PENDING : AK_STATUS_SUCCESS;
}

AK_STATUS AkProtocolStopResponse(HANDLE file, UINT64 id, UINT32 handle, LONG status, UINT32 attempt)
{
    CHECK(handle == published && !removals && stops == results + 1);
    CHECK(attempt == cases[results].Attempt && status == cases[results].Payload);
    ++acks;
    if (attempt == 7) {
        CHECK(SetEvent(answering));
        CHECK(WaitForSingleObject(finish_answer, 3000) == WAIT_OBJECT_0);
    }
    return cases[results].Result;
}

AK_STATUS AkProtocolSweep(HANDLE file, UINT64 id, YUMEDISK_COMMAND kind)
{
    CHECK(kind == YumeDiskCommandRemoveAllDisks);
    return AK_STATUS_SUCCESS;
}
AK_STATUS AkProtocolRemoveDisk(HANDLE file, UINT64 id, UINT32 handle, ULONG flags) { abort(); }
AK_STATUS AkProtocolOpenControlDevice(HANDLE* file) { abort(); }
AK_STATUS AkProtocolQueryKmdfInfo(HANDLE file, YUMEDISK_KMDF_INFO* info, UINT64* id) { abort(); }
AK_STATUS AkProtocolSendHeartbeat(HANDLE file, UINT64 id) { abort(); }
void AkProtocolCancelBatch(HANDLE file, AK_ASYNC_IO* io, const AK_MESSAGE_BUFFER* request) { abort(); }

static void CheckResponse(AK_RESPONSE_TYPE type)
{
    AK_RESPONSE response;
    CHECK(AkResponseQueueWait(&session.Responses, 0, &response) == AK_STATUS_SUCCESS);
    CHECK(response.Type == type && response.DiskHandle == published && published != 0);
}

static AK_EVENT_RESULT AK_CALL OnEvent(void* ctx, const AK_DISK_EVENT* event)
{
    if (event->Type == AkDiskEventStopRequest) {
        CHECK(!removals && stops == results && stops < ARRAYSIZE(cases));
        CHECK(event->Flags == cases[stops].Attempt && event->Status == AK_STATUS_SUCCESS);
        if (scenario == Publish) CheckResponse(AkResponseDiskOnline);
        runtime_id = event->DiskRuntimeId;
        callback_thread = GetCurrentThreadId();
        return cases[stops++].Decision;
    } else if (event->Type == AkDiskEventStopResult) {
        CHECK(!removals && stops == results + 1 && callback_thread == GetCurrentThreadId());
        CHECK(runtime_id == event->DiskRuntimeId && event->Flags == cases[results].Attempt);
        CHECK(event->Status == cases[results].Result);
        if (scenario == Publish) {
            AK_DISK* disk = AkSessionFindDiskByHandle(&session, published);
            CHECK(disk && disk->StopRequested && !AkDiskGateEnter(disk));
            AkObjectRelease(&disk->Header);
        }
        ++results;
        return AkEventFailed; /* Ignored, including for an accepted approval. */
    } else {
        CHECK(event->Type == AkDiskEventDeviceRemoved && !removals);
        CHECK(!event->Flags && event->Status == AK_STATUS_SUCCESS && stops == results);
        CHECK(results == (scenario == Publish ? 1 : ARRAYSIZE(cases)));
        ++removals;
        if (scenario == Concurrent) {
            CHECK(SetEvent(entered));
            CHECK(WaitForSingleObject(resume, 3000) == WAIT_OBJECT_0);
        }
    }
    return AkEventHandled;
}

static DWORD WINAPI DeliverStop(void* context)
{
    Dispatch(published, YumeDiskDiskEventStopRequest, 7, AK_STATUS_SUCCESS);
    return 0;
}

static DWORD WINAPI DeliverRemoval(void* context)
{
    Dispatch(published, YumeDiskDiskEventDeviceRemoved, 0, AK_STATUS_SUCCESS);
    return 0;
}

static DWORD WINAPI RemoveAll(void* context)
{
    CHECK(AkSessionRemoveAll(&session) == AK_STATUS_SUCCESS);
    return 0;
}

static void CheckConcurrentRemoval(void)
{
    AK_DISK* disk = AkSessionFindDiskByHandle(&session, published);
    HANDLE owner, sweep, stop;
    LONG refs;
    BOOLEAN closed = FALSE;
    CHECK(disk != NULL);
    CheckResponse(AkResponseDiskOnline);
    entered = AkCreateManualEvent();
    resume = AkCreateManualEvent();
    answering = AkCreateManualEvent();
    finish_answer = AkCreateManualEvent();
    CHECK(entered && resume && answering && finish_answer);
    Dispatch(published, YumeDiskDiskEventStopRequest, 3, AK_STATUS_SUCCESS);
    CHECK(!disk->StopRequested && AkDiskGateEnter(disk));
    AkDiskGateLeave(disk);
    Dispatch(published, YumeDiskDiskEventStopRequest, 4, AK_STATUS_SUCCESS);
    Dispatch(published, YumeDiskDiskEventStopRequest, 5, AK_STATUS_SUCCESS);
    session.TransportReady = 0;
    Dispatch(published, YumeDiskDiskEventStopRequest, 6, AK_STATUS_SUCCESS);
    session.TransportReady = 1;
    CHECK(results == 5 && acks == 4 && disk->Lifecycle == AkStateRunning && !disk->StopRequested);

    /* Close the gate while StopResponse is in flight. StopResult must still
       reach the original context before DeviceRemoved can run. */
    stop = AkStartThread(DeliverStop, NULL);
    CHECK(stop && WaitForSingleObject(answering, 3000) == WAIT_OBJECT_0);
    AkDiskSetBroken(disk, AK_STATUS_UNSUCCESSFUL);
    owner = AkStartThread(DeliverRemoval, NULL);
    CHECK(owner);
    while (!closed) {
        AcquireSRWLockShared(&disk->GateLock);
        closed = disk->GateClosed;
        ReleaseSRWLockShared(&disk->GateLock);
        if (!closed) Sleep(1);
    }
    CHECK(!AkDiskGateEnter(disk) && AkDiskGateActive(disk) == 1);
    CHECK(AkDiskRemove(disk) == AK_STATUS_DEVICE_BUSY);
    CHECK(WaitForSingleObject(entered, 0) == WAIT_TIMEOUT);
    CHECK(SetEvent(finish_answer));
    AkJoinThread(&stop);
    CHECK(results == 6 && acks == 5);
    CloseHandle(answering);
    CloseHandle(finish_answer);
    CHECK(WaitForSingleObject(entered, 3000) == WAIT_OBJECT_0);
    CHECK(AkDiskGateActive(disk) == 1 && disk->Handle == published);

    /* The sweep pins its snapshot before waiting for the removal owner. */
    refs = AkAtomicRead(&disk->Header.RefCount);
    sweep = AkStartThread(RemoveAll, NULL);
    CHECK(sweep);
    while (AkAtomicRead(&disk->Header.RefCount) == refs) {
        CHECK(WaitForSingleObject(sweep, 1) == WAIT_TIMEOUT);
    }
    CHECK(WaitForSingleObject(sweep, 20) == WAIT_TIMEOUT);
    CHECK(SetEvent(resume));
    AkJoinThread(&owner);
    AkJoinThread(&sweep);
    CloseHandle(entered);
    CloseHandle(resume);
    CHECK(disk->Lifecycle == AkStateClosed && !AkDiskGateActive(disk));
    CHECK(disk->Handle == published && AkDiskRemove(disk) == AK_STATUS_NOT_FOUND);
    AkObjectRelease(&disk->Header);
}

/* A stalled write worker cannot hold the session event thread past the
   KMDF deadline or leave the manual-reset drain request signalled. */
static void CheckDrainDeadline(void)
{
    AK_DISK disk = {0};
    AK_WRITE_WORKER worker = {0};
    ULONGLONG now;
    disk.WriteWorkers = &worker;
    disk.Params.WriteWorkerCount = 1;
    disk.WriteDrainEvent = AkCreateManualEvent();
    disk.WriteDrainDone = AkCreateManualEvent();
    disk.StopEvent = AkCreateManualEvent();
    CHECK(disk.WriteDrainEvent && disk.WriteDrainDone && disk.StopEvent);
    CHECK(QueryUnbiasedInterruptTime(&now));
    CHECK(!AkDiskWritePlaneDrainCompleted(&disk, now + 10000u));
    CHECK(WaitForSingleObject(disk.WriteDrainEvent, 0) == WAIT_TIMEOUT);
    worker.Finished = 1;
    CHECK(AkDiskWritePlaneDrainCompleted(&disk, MAXULONGLONG));
    CloseHandle(disk.WriteDrainEvent);
    CloseHandle(disk.WriteDrainDone);
    CloseHandle(disk.StopEvent);
}

int main(void)
{
    CheckDrainDeadline();
    AK_HANDLE_ENTRY entries[2] = {0};
    AK_HANDLE_TABLE disks = AK_HANDLE_TABLE_INIT(entries, AkObjectTypeDisk);
    AK_DISK_PARAMS params = {0};
    AK_DISK_OPS ops = {0};
    AK_OBJECT_HEADER* stale;
    session.Header.RefCount = 1;
    session.Lifecycle = AkStateRunning;
    session.DiskHandles = &disks;
    session.TransportReady = 1;
    session.SessionId = 7;
    InitializeSRWLock(&session.LifecycleLock);
    InitializeSRWLock(&session.DisksLock);
    AkQueueInitialize(&session.Responses.State);
    AkQueueInitialize(&session.Notices.State);
    params.PageDelivery = 1;
    params.MediaSection = 1;
    params.DiskSizeBytes = 1024 * 1024;
    params.SectorSize = 512;
    ops.on_event = OnEvent;

    scenario = Rollback;
    CHECK(AkDiskCreate(&session, &params, &ops, NULL, &published) == AK_STATUS_DELETE_PENDING);
    CHECK(!published && !session.DiskCount && !entries[1].Object && session.Header.RefCount == 1);
    CHECK(!stops && !acks && !removals && !session.Responses.State.Queued);

    scenario = Publish;
    CHECK(AkDiskCreate(&session, &params, &ops, NULL, &published) == AK_STATUS_SUCCESS);
    CheckResponse(AkResponseDiskRemoved);
    CHECK(removals == 1 && !session.DiskCount && session.Header.RefCount == 1);
    CHECK(AkHandleLookup(&disks, published, &stale) == AK_STATUS_NOT_FOUND);

    scenario = Concurrent;
    removals = 0;
    CHECK(AkDiskCreate(&session, &params, &ops, NULL, &published) == AK_STATUS_SUCCESS);
    YUMEDISK_DISK_EVENT expired = {0};
    expired.EventKind = YumeDiskDiskEventStopRequest;
    expired.Flags = 3;
    expired.DiskHandle = published;
    expired.Deadline = 1;
    AkEventDispatch(&session, &expired);
    CHECK(stops == 1 && acks == 1 && results == 1 && !removals);
    CheckConcurrentRemoval();
    CheckResponse(AkResponseDiskRemoved);
    CHECK(removals == 1 && !session.DiskCount && session.Header.RefCount == 1);
    CHECK(!session.Responses.State.Count && session.Responses.State.Queued == 4);
    CHECK(AkHandleLookup(&disks, published, &stale) == AK_STATUS_NOT_FOUND);
    return 0;
}
