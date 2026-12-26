#include "data/read.h"
#include "event/event.h"
#include <stdio.h>
#include <stdlib.h>

/* Count resources on the constructing thread. Started workers wait at the
   publication gate and can free their own batches concurrently on rollback. */
static UINT32 fail_at, attempts, starts;
static volatile LONG allocations;
static BOOLEAN fail_first_post;

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "failure point %u, line %d: %s\n", fail_at, __LINE__, #expr); return 1; \
} } while (0)

void* AkAllocZero(size_t size)
{
    void* memory;
    if (++attempts == fail_at) return NULL;
    memory = calloc(1, size);
    if (memory) InterlockedIncrement(&allocations);
    return memory;
}

void AkFree(void* memory)
{
    if (memory) InterlockedDecrement(&allocations);
    free(memory);
}

HANDLE AkCreateManualEvent(void)
{
    if (++attempts == fail_at) {
        SetLastError(ERROR_NO_SYSTEM_RESOURCES);
        return NULL;
    }
    return CreateEventW(NULL, TRUE, FALSE, NULL);
}

/* Keep the real session thread lifetime without posting a driver request. */
static DWORD WINAPI IdleEvents(void* context)
{
    AK_SESSION* session = context;
    AkSessionEventStarted(session, AK_STATUS_SUCCESS);
    return WaitForSingleObject(session->StopEvent, INFINITE);
}

HANDLE AkStartThread(LPTHREAD_START_ROUTINE entry, void* context)
{
    if (++attempts == fail_at) return NULL;
    if (entry == AkSessionEventThreadProc) {
        AK_SESSION* session = (AK_SESSION*)context;
        if (!session->EventRequest.Message || !session->EventIo.Overlapped.hEvent) abort();
        /* A real event handle cannot accept a driver IOCTL. */
        if (!fail_first_post) entry = IdleEvents;
    }
    ++starts;
    return CreateThread(NULL, 0, entry, context, 0, NULL);
}

/* A disk that never reaches publication must not call the host. */
static AK_STATUS AK_CALL Read(void* ctx, const AK_READ_OP* op, void* out, UINT32* length) { abort(); }
static void* AK_CALL Acquire(void* ctx, UINT32 size) { abort(); }
static void AK_CALL Release(void* ctx, void* slot, UINT32 size) { abort(); }
static AK_STATUS AK_CALL Stage(void* ctx, const AK_WRITE_OP* op, void* slot,
    UINT32 capacity, const void* data, UINT32 length, void** replacement) { abort(); }
static AK_EVENT_RESULT AK_CALL OnEvent(void* ctx, const AK_DISK_EVENT* event) { abort(); }
static void AK_CALL Finish(void* ctx, UINT64 id, AK_STATUS status) { abort(); }

static int Sweep(BOOLEAN page)
{
    AK_HANDLE_ENTRY entries[2] = {0};
    AK_HANDLE_TABLE disks = AK_HANDLE_TABLE_INIT(entries, AkObjectTypeDisk);
    AK_SESSION session = {0};
    AK_DISK_OPS ops = {Read, Acquire, Release, Stage, OnEvent, Finish};
    AK_DISK_PARAMS params = {0};
    UINT32 points = 0;
    DWORD before = 0, after;

    session.Header.RefCount = 1;
    session.DiskHandles = &disks;
    InitializeSRWLock(&session.DisksLock);
    AkQueueInitialize(&session.Responses.State);
    params.DiskSizeBytes = 1024 * 1024;
    params.SectorSize = 512;
    params.QueueDepth = params.AckBatchMaxRanges = 8;
    params.ReadWorkerCount = params.WriteWorkerCount = 2;
    params.WriteSlotBytes = 65536;
    params.PageDelivery = page;
    params.MediaSection = page ? 1 : 0;

    /* The first pass reaches transport failure and counts every allocation,
       event and thread. Fail each in turn, then repeat the full path. */
    for (fail_at = 0; fail_at <= points + 1; ++fail_at) {
        AK_DISK_HANDLE handle = 1;
        AK_STATUS status;
        attempts = starts = 0;
        status = AkDiskCreate(&session, &params, &ops, NULL, &handle);
        if (fail_at == 0 || fail_at > points) {
            CHECK(status == AK_STATUS_DEVICE_NOT_READY);
            CHECK(starts == (page ? 0u : 4u));
            if (fail_at == 0) points = attempts;
        } else {
            CHECK(status == AK_STATUS_INSUFFICIENT_RESOURCES);
        }
        CHECK(handle == 0 && entries[1].Object == NULL);
        CHECK(session.DiskCount == 0 && session.Header.RefCount == 1);
        CHECK(session.Responses.State.Queued == 0 && allocations == 0);
        CHECK(GetProcessHandleCount(GetCurrentProcess(), &after));
        if (fail_at == 0) before = after;
        CHECK(after == before);
    }
    printf("%s rollback points=%u\n", page ? "page" : "slot", points);
    return 0;
}

static DWORD open_error;
static UINT32 open_count;

static void AK_CALL ClobberError(void* ctx, INT level, const char* message)
{
    SetLastError(ERROR_INVALID_DATA);
}

/* The fake control file is a real handle so the leak check covers it too. */
AK_STATUS AkProtocolOpenControlDevice(HANDLE* file)
{
    ++open_count;
    if (open_error) {
        *file = INVALID_HANDLE_VALUE;
        SetLastError(open_error);
        return AkStatusFromWin32(open_error);
    }
    *file = AkCreateManualEvent();
    return *file ? AK_STATUS_SUCCESS : AK_STATUS_INSUFFICIENT_RESOURCES;
}

AK_STATUS AkProtocolQueryKmdfInfo(HANDLE file, YUMEDISK_KMDF_INFO* info, UINT64* id)
{
    info->VersionBe = AK_VERSION_BE;
    info->MaxDisks = 16u;
    *id = 1;
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkProtocolSendHeartbeat(HANDLE file, UINT64 id) { return AK_STATUS_SUCCESS; }
static LONG close_count;
AK_STATUS AkProtocolSweep(HANDLE file, UINT64 id, YUMEDISK_COMMAND kind)
{
    if (kind != YumeDiskCommandCloseSession || !file || id != 1) abort();
    InterlockedIncrement(&close_count);
    return AK_STATUS_CANCELLED; /* A terminal result must never restart close. */
}

static AK_HANDLE_ENTRY session_entries[2];
static AK_HANDLE_TABLE sessions = AK_HANDLE_TABLE_INIT(session_entries, AkObjectTypeSession);

static DWORD WINAPI CloseSession(void* context)
{
    AK_SESSION_HANDLE handle = *(AK_SESSION_HANDLE*)context;
    AK_OBJECT_HEADER* object;
    if (AkHandleLookup(&sessions, handle, &object) != AK_STATUS_SUCCESS) return 1;
    AkSessionClose((AK_SESSION*)object, &sessions, handle);
    return 0;
}

static int CheckSession(void)
{
    AK_HANDLE_ENTRY disk_entries[2] = {0};
    AK_HANDLE_TABLE disks = AK_HANDLE_TABLE_INIT(disk_entries, AkObjectTypeDisk);
    AK_OPEN_PARAMS open = {64, 64};
    AK_SESSION_HANDLE handle = 0;
    AK_OBJECT_HEADER* pin;
    AK_OBJECT_HEADER* stale;
    AK_RESPONSE response;
    HANDLE closer;
    UINT32 points;
    DWORD before, after;

    CHECK(GetProcessHandleCount(GetCurrentProcess(), &before));
    fail_at = attempts = 0;
    open.LogFn = ClobberError;
    open_error = ERROR_BUSY;
    open_count = 0;
    CHECK(AkSessionOpen(&open, &sessions, &disks, &handle) == AK_STATUS_DEVICE_BUSY);
    CHECK(GetLastError() == ERROR_BUSY && !handle && open_count == 1 && allocations == 0);
    open_error = ERROR_FILE_NOT_FOUND;
    CHECK(AkSessionOpen(&open, &sessions, &disks, &handle) == AK_STATUS_NOT_FOUND);
    CHECK(GetLastError() == ERROR_FILE_NOT_FOUND && !handle && open_count == 2 && allocations == 0);
    CHECK(GetProcessHandleCount(GetCurrentProcess(), &after) && after == before);
    open_error = 0;
    open.LogFn = NULL;
    attempts = 0;
    CHECK(AkSessionOpen(&open, &sessions, &disks, &handle) == AK_STATUS_SUCCESS);
    points = attempts;
    CHECK(AkHandleLookup(&sessions, handle, &pin) == AK_STATUS_SUCCESS);
    {
        AK_SESSION* session = (AK_SESSION*)pin;
        AK_SESSION_NOTICE notice;
        HANDLE file;
        UINT64 id;
        CHECK(session->KmdfMaxDisks == 16u);
        AkSessionSetBroken(session, AK_STATUS_UNSUCCESSFUL);
        AkSessionSetBroken(session, AK_STATUS_CANCELLED);
        CHECK(AkAtomicRead(&session->Lifecycle) == AkStateBroken);
        CHECK(AkSessionGetTransport(session, &file, &id) == AK_STATUS_DEVICE_NOT_READY);
        CHECK(AkNoticeQueueWait(&session->Notices, 0, &notice) == AK_STATUS_SUCCESS);
        CHECK(notice.Type == AkSessionNoticeBroken && notice.Status == AK_STATUS_UNSUCCESSFUL);
        CHECK(session->Notices.State.Queued == 1);
    }
    closer = CreateThread(NULL, 0, CloseSession, &handle, 0, NULL);
    CHECK(closer != NULL);
    /* Retirement and queue closure must precede the wait for our pin. */
    CHECK(AkResponseQueueWait(&((AK_SESSION*)pin)->Responses, 3000, &response) == AK_STATUS_NOT_FOUND);
    CHECK(AkHandleLookup(&sessions, handle, &stale) == AK_STATUS_NOT_FOUND);
    CHECK(WaitForSingleObject(closer, 0) == WAIT_TIMEOUT);
    AkObjectRelease(pin);
    CHECK(WaitForSingleObject(closer, 3000) == WAIT_OBJECT_0);
    CloseHandle(closer);
    CHECK(close_count == 1 && allocations == 0);

    /* First post rejected before publication. Neither the thread nor the
       temporary control handle may escape the open transaction. */
    fail_first_post = TRUE;
    handle = 1;
    CHECK(AkSessionOpen(&open, &sessions, &disks, &handle) == AK_STATUS_INVALID_PARAMETER);
    CHECK(!handle && allocations == 0 && session_entries[1].Object == NULL);
    CHECK(GetProcessHandleCount(GetCurrentProcess(), &after) && before == after);
    fail_first_post = FALSE;

    /* Exhaust the only slot for the final pass, after both threads started. */
    session_entries[1].Generation = 0xffffu;
    for (fail_at = 1; fail_at <= points + 1; ++fail_at) {
        attempts = 0;
        handle = 1;
        CHECK(AkSessionOpen(&open, &sessions, &disks, &handle) == AK_STATUS_INSUFFICIENT_RESOURCES);
        CHECK(handle == 0 && allocations == 0 && session_entries[1].Object == NULL);
        CHECK(GetProcessHandleCount(GetCurrentProcess(), &after) && before == after);
    }
    printf("session rollback points=%u\n", points + 1);
    return 0;
}

static UINT32 returned_leases;

static void AK_CALL ReleaseLeases(void* ctx, UINT32 count)
{
    AK_DISK* disk = ctx;
    if (AkDiskGateActive(disk) != 1) abort();
    returned_leases += count;
}

static int CheckBatchOwnership(void)
{
    AK_BATCH_CONTEXT batch = {0};
    AK_DISK disk = {0};
    UINT32 base = AkReadPayloadBase(2);
    BYTE* original;
    attempts = fail_at = 0;
    CHECK(AkBatchInitialize(&batch, 0, 2, 512, base,
        (ULONG)YUMEDISK_READ_BATCH_SIZE(2)) == AK_STATUS_SUCCESS);
    original = batch.Buffer;
    fail_at = attempts + 1;
    CHECK(AkBatchReserve(&batch, base, 0) == AK_STATUS_SUCCESS);
    CHECK(AkBatchReserve(&batch, base, (UINT64)MAXDWORD + 1) == AK_STATUS_INVALID_PARAMETER);
    CHECK(AkBatchReserve(&batch, base, MAXDWORD) == AK_STATUS_INVALID_PARAMETER);
    CHECK(AkBatchReserve(&batch, base, 4096) == AK_STATUS_INSUFFICIENT_RESOURCES);
    CHECK(batch.Buffer == original && batch.BufferCapacity == base + 1024 && batch.SlotStride == 512);
    CHECK(AkBatchReserve(&batch, base, 4096) == AK_STATUS_SUCCESS);
    CHECK(batch.BufferCapacity == base + 8192 && batch.SlotStride == 4096);
    AkDiskGateInitialize(&disk);
    disk.DiskCtx = &disk;
    AkDiskGateClose(&disk);
    batch.DirectLeaseCount = 2;
    AkBatchReleaseLeases(&disk, &batch, ReleaseLeases);
    AkBatchReleaseLeases(&disk, &batch, ReleaseLeases);
    CHECK(returned_leases == 2 && !batch.DirectLeaseCount && !AkDiskGateActive(&disk));
    AkBatchDestroy(&batch);
    CHECK(!allocations && !batch.Buffer && !batch.SlotStride && !batch.BufferCapacity);
    CHECK(AkBatchInitialize(&batch, 0, 2, 512, base,
        (ULONG)YUMEDISK_READ_BATCH_SIZE(2)) == AK_STATUS_SUCCESS);
    CHECK(batch.Buffer && batch.BufferCapacity == base + 1024);
    AkBatchDestroy(&batch);
    CHECK(!allocations);
    return 0;
}

int main(void)
{
    return CheckBatchOwnership() || Sweep(FALSE) || Sweep(TRUE) || CheckSession();
}
