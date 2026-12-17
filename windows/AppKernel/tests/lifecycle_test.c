/* Run manually in a test VM with the KMDF and SCSI drivers installed. */
#include "appkernel.h"

#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DISK_BYTES (64u * 1024u * 1024u)
#define MARKER_OFFSET (1024u * 1024u)
#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d failed: %s\n", __LINE__, #expr); \
    goto cleanup; \
} } while (0)

/* The parent compares this timestamp with process termination, not startup.
   Do not call AkClose: pending IOCTLs must be cancelled by Windows itself. */
static void ExitWithoutClose(void)
{
    printf("exit_tick=%llu\n", GetTickCount64());
    fflush(stdout);
    ExitProcess(33);
}

static AK_EVENT_RESULT AK_CALL OnEvent(void* context, const AK_DISK_EVENT* event)
{
    if (context != NULL && event->Type == AkDiskEventStopRequest) {
        printf("exit without ACK or AkClose, attempt=%u\n", event->Flags);
        ExitWithoutClose();
    }
    return AkEventHandled;
}

static AK_STATUS CreatePageDisk(AK_SESSION_HANDLE session, UINT32 token,
                                DWORD section_bytes, AK_DISK_HANDLE* disk, BYTE* marker)
{
    AK_DISK_PARAMS params = {0};
    AK_DISK_OPS ops = {0};
    HANDLE section;
    AK_STATUS status;

    section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                 0, section_bytes, NULL);
    if (section == NULL) {
        fprintf(stderr, "CreateFileMapping failed (%lu)\n", GetLastError());
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }
    if (marker != NULL) {
        void* view = MapViewOfFile(section, FILE_MAP_WRITE, 0, MARKER_OFFSET, 4096);
        if (view == NULL) {
            CloseHandle(section);
            return AK_STATUS_INSUFFICIENT_RESOURCES;
        }
        memcpy(view, marker, 4096);
        UnmapViewOfFile(view);
    }
    params.ClientToken = token;
    params.SectorSize = 512;
    params.DiskSizeBytes = DISK_BYTES;
    params.PageDelivery = 1;
    params.MediaSection = (UINT64)(ULONG_PTR)section;
    wcscpy_s(params.FriendlyName, _countof(params.FriendlyName), L"YD lifecycle RAM");
    ops.on_event = OnEvent;
    status = AkCreateDisk(session, &params, &ops, marker, disk);
    CloseHandle(section);
    printf("create token=%u status=%08lx handle=%08x\n", token, (ULONG)status, *disk);
    return status;
}

/* Empty, read-only RAM media. Both worker types still post their batches. */
static AK_STATUS AK_CALL ReadZeros(void* ctx, const AK_READ_OP* op, void* out, UINT32* length)
{
    memset(out, 0, op->DataLength);
    *length = op->DataLength;
    return AK_STATUS_SUCCESS;
}

static void* AK_CALL AllocateSlot(void* ctx, UINT32 bytes) { return malloc(bytes); }
static void AK_CALL FreeSlot(void* ctx, void* buffer, UINT32 bytes) { free(buffer); }
static void AK_CALL FinishWrite(void* ctx, UINT64 id, AK_STATUS status) {}

static AK_STATUS AK_CALL RejectWrite(void* ctx, const AK_WRITE_OP* op, void* slot,
    UINT32 capacity, const void* data, UINT32 length, void** replacement)
{
    *replacement = slot;
    return AK_STATUS_UNSUCCESSFUL;
}

static int CreateSlotDisk(AK_SESSION_HANDLE session, const AK_DISK_OPS* ops, void* context,
                          BOOLEAN read_only, AK_DISK_HANDLE* disk)
{
    AK_DISK_PARAMS params = {0};
    AK_RESPONSE response;

    params.ReadOnly = read_only;
    params.DiskSizeBytes = DISK_BYTES;
    params.SectorSize = 512;
    params.QueueDepth = params.AckBatchMaxRanges = 32;
    params.ReadWorkerCount = params.WriteWorkerCount = 2;
    params.WriteSlotBytes = 1024 * 1024;
    wcscpy_s(params.FriendlyName, _countof(params.FriendlyName), L"YD lifecycle RAM");
    return AkCreateDisk(session, &params, ops, context, disk) == AK_STATUS_SUCCESS &&
           AkWaitResponse(session, 5000, &response) == AK_STATUS_SUCCESS &&
           response.Type == AkResponseDiskOnline && response.DiskHandle == *disk;
}

static int ExitIdle(const AK_OPEN_PARAMS* open, int batches)
{
    AK_SESSION_HANDLE session = 0;
    AK_SESSION_STATS stats;
    UINT64 heartbeat, start;

    CHECK(AkOpen(open, &session) == AK_STATUS_SUCCESS);
    if (batches) {
        AK_DISK_OPS ops = {ReadZeros, AllocateSlot, FreeSlot, RejectWrite, OnEvent, FinishWrite};
        AK_DISK_HANDLE disk;
        CHECK(CreateSlotDisk(session, &ops, NULL, TRUE, &disk));
    }
    /* Align the probe with a heartbeat so the watchdog cannot mask a hang. */
    CHECK(AkQuerySessionStats(session, &stats) == AK_STATUS_SUCCESS);
    heartbeat = stats.HeartbeatSent;
    start = GetTickCount64();
    do {
        Sleep(10);
        CHECK(GetTickCount64() - start < 3000);
        CHECK(AkQuerySessionStats(session, &stats) == AK_STATUS_SUCCESS);
    } while (stats.HeartbeatSent == heartbeat);
    ExitWithoutClose();
cleanup:
    if (session != 0) AkClose(session);
    return 1;
}

/* Opt-in only. The test VM must have just PhysicalDrive0 before creation. */
static HANDLE OpenMarkedDisk(DWORD access, const BYTE* marker, BYTE* buffer)
{
    HANDLE drive;
    LARGE_INTEGER offset;
    DWORD bytes, i;
    WCHAR path[48];
    offset.QuadPart = MARKER_OFFSET;
    /* A stopped adapter can retain its disk number until PnP catches up.
       Only probe the VM's nonboot test range, and require the fresh marker. */
    for (i = 0; i < 100 * 8; ++i) {
        GET_LENGTH_INFORMATION length;
        if (i % 8 == 0) Sleep(150);
        swprintf_s(path, ARRAYSIZE(path), L"\\\\.\\PhysicalDrive%lu", 1 + i % 8);
        drive = CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, NULL);
        if (drive == INVALID_HANDLE_VALUE) {
            continue;
        }
        /* Never write or eject unless this exact handle reads our fresh RAM marker. */
        if (DeviceIoControl(drive, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &length,
                            sizeof(length), &bytes, NULL) && length.Length.QuadPart == DISK_BYTES &&
            SetFilePointerEx(drive, offset, NULL, FILE_BEGIN) &&
            ReadFile(drive, buffer, 4096, &bytes, NULL) && bytes == 4096 &&
            memcmp(marker, buffer, 4096) == 0) {
            return drive;
        }
        CloseHandle(drive);
    }
    return INVALID_HANDLE_VALUE;
}

typedef struct {
    volatile LONG64 AcceptedId, FailedId;
    volatile LONG Committed, RolledBack, Stops, Errors;
    BYTE Marker[4096];
} EJECT_TEST;

static AK_STATUS AK_CALL ReadMarker(void* ctx, const AK_READ_OP* op, void* out, UINT32* length)
{
    EJECT_TEST* test = ctx;
    UINT64 start = max(op->OffsetBytes, MARKER_OFFSET);
    UINT64 end = min(op->OffsetBytes + op->DataLength, MARKER_OFFSET + sizeof(test->Marker));
    ReadZeros(ctx, op, out, length);
    if (start < end) {
        memcpy((BYTE*)out + (start - op->OffsetBytes), test->Marker + (start - MARKER_OFFSET), end - start);
    }
    return AK_STATUS_SUCCESS;
}

/* The dying host must own both handles. Expect exit 33, then verify reopen. */
static int ExitOnStop(const AK_OPEN_PARAMS* open, BOOLEAN slots)
{
    AK_SESSION_HANDLE session = 0;
    AK_DISK_HANDLE disk = 0;
    HANDLE drive = INVALID_HANDLE_VALUE;
    EJECT_TEST test = {0};
    BYTE* buffer = VirtualAlloc(NULL, sizeof(test.Marker), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    DWORD bytes;

    CHECK(buffer != NULL);
    CHECK(BCryptGenRandom(NULL, test.Marker, sizeof(test.Marker), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0);
    CHECK(AkOpen(open, &session) == AK_STATUS_SUCCESS);
    if (slots) {
        AK_DISK_OPS ops = {ReadMarker, AllocateSlot, FreeSlot, RejectWrite, OnEvent, FinishWrite};
        CHECK(CreateSlotDisk(session, &ops, &test, FALSE, &disk));
    } else {
        CHECK(CreatePageDisk(session, 7, DISK_BYTES, &disk, test.Marker) == AK_STATUS_SUCCESS);
    }
    drive = OpenMarkedDisk(GENERIC_READ, test.Marker, buffer);
    CHECK(drive != INVALID_HANDLE_VALUE);
    DeviceIoControl(drive, IOCTL_STORAGE_EJECT_MEDIA, NULL, 0, NULL, 0, &bytes, NULL);
    fprintf(stderr, "eject returned without process exit\n");
cleanup:
    if (drive != INVALID_HANDLE_VALUE) CloseHandle(drive);
    if (session != 0) AkClose(session);
    if (buffer != NULL) VirtualFree(buffer, 0, MEM_RELEASE);
    return 1;
}

static AK_STATUS AK_CALL StageForEject(void* ctx, const AK_WRITE_OP* op, void* slot,
    UINT32 capacity, const void* data, UINT32 length, void** replacement)
{
    EJECT_TEST* test = ctx;
    *replacement = slot;
    if (op->OffsetBytes == 3 * MARKER_OFFSET) {
        InterlockedExchange64(&test->AcceptedId, op->EventId);
        return AK_STATUS_SUCCESS;
    }
    if (op->OffsetBytes == 4 * MARKER_OFFSET) {
        InterlockedExchange64(&test->FailedId, op->EventId);
    }
    return AK_STATUS_UNSUCCESSFUL;
}

static void AK_CALL FinishForEject(void* ctx, UINT64 id, AK_STATUS status)
{
    EJECT_TEST* test = ctx;
    if (id == (UINT64)InterlockedCompareExchange64(&test->FailedId, 0, 0)) {
        if (status == AK_STATUS_SUCCESS) InterlockedIncrement(&test->Errors);
        Sleep(450); /* The raw write has failed, but rollback is still in progress. */
        InterlockedIncrement(&test->RolledBack);
    } else if (id == (UINT64)InterlockedCompareExchange64(&test->AcceptedId, 0, 0)) {
        if (status != AK_STATUS_SUCCESS) InterlockedIncrement(&test->Errors);
        InterlockedIncrement(&test->Committed);
    }
}

static AK_EVENT_RESULT AK_CALL CheckHandoff(void* ctx, const AK_DISK_EVENT* event)
{
    EJECT_TEST* test = ctx;
    if (event->Type == AkDiskEventStopRequest) {
        if (test->Committed != 1 || test->RolledBack != 1) InterlockedIncrement(&test->Errors);
        InterlockedIncrement(&test->Stops);
    }
    return AkEventHandled;
}

/* Keep the backing bytes stable until release_read_sources. Only the marker
   uses DIRECT, so background partition probes also exercise the copy path. */
typedef struct {
    EJECT_TEST Media;
    volatile LONG Acquired, Released, Late, Results, Removed;
    UINT32 Attempt;
} HANDOFF_TEST;

static AK_STATUS AK_CALL MarkerSource(void* ctx, const AK_READ_OP* op,
                                      const void** out, UINT32* length)
{
    HANDOFF_TEST* test = ctx;
    if (op->OffsetBytes != MARKER_OFFSET || op->DataLength != sizeof(test->Media.Marker))
        return AK_STATUS_NOT_SUPPORTED;
    *out = test->Media.Marker;
    *length = sizeof(test->Media.Marker);
    InterlockedIncrement(&test->Acquired);
    return AK_STATUS_SUCCESS;
}

static void AK_CALL ReleaseMarker(void* ctx, UINT32 count)
{
    HANDOFF_TEST* test = ctx;
    if (InterlockedExchangeAdd(&test->Released, (LONG)count) + (LONG)count > test->Acquired)
        InterlockedIncrement(&test->Media.Errors);
}

static AK_EVENT_RESULT AK_CALL DecideEject(void* ctx, const AK_DISK_EVENT* event)
{
    HANDOFF_TEST* test = ctx;
    if (event->Type == AkDiskEventStopResult) {
        LONG index = InterlockedIncrement(&test->Results);
        AK_STATUS expected = index == 3 ? AK_STATUS_INVALID_PARAMETER : AK_STATUS_SUCCESS;
        printf("stop result attempt=%u status=%08lx\n", event->Flags, (ULONG)event->Status);
        if (event->Flags != test->Attempt || index != test->Media.Stops || event->Status != expected)
            InterlockedIncrement(&test->Media.Errors);
        return AkEventHandled;
    }
    if (event->Type == AkDiskEventDeviceRemoved) {
        if (test->Results != 4) InterlockedIncrement(&test->Media.Errors);
        InterlockedIncrement(&test->Removed);
        return AkEventHandled;
    }
    if (event->Type != AkDiskEventStopRequest || test->Media.Stops != test->Results)
        InterlockedIncrement(&test->Media.Errors);
    if (!event->Flags || test->Attempt == event->Flags) InterlockedIncrement(&test->Media.Errors);
    test->Attempt = event->Flags;
    switch (InterlockedIncrement(&test->Media.Stops)) {
    case 1: return AkEventNotHandled;
    case 2: return AkEventFailed;
    case 3:
        Sleep(3800); /* An approval after the deadline cannot accept a later eject. */
        InterlockedIncrement(&test->Late);
        return AkEventHandled;
    default: return AkEventHandled;
    }
}

static int Handoff(const AK_OPEN_PARAMS* open)
{
    HANDOFF_TEST test = {0};
    AK_DISK_OPS ops = {ReadMarker, AllocateSlot, FreeSlot, StageForEject, DecideEject, FinishForEject};
    AK_SESSION_HANDLE session = 0;
    AK_DISK_HANDLE disk = 0;
    AK_RESPONSE response;
    HANDLE drive = INVALID_HANDLE_VALUE;
    BYTE* buffer = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    DWORD bytes;
    int result = 1;
    ops.read_source = MarkerSource;
    ops.release_read_sources = ReleaseMarker;
    CHECK(buffer != NULL);
    CHECK(BCryptGenRandom(NULL, test.Media.Marker, sizeof(test.Media.Marker), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0);
    CHECK(AkOpen(open, &session) == AK_STATUS_SUCCESS);
    /* All malformed geometry must roll back without publishing a disk. */
    for (int i = 0; i < 4; ++i) {
        const UINT32 sizes[] = {0, 256, 513, 65536};
        AK_DISK_PARAMS bad = {0};
        bad.DiskSizeBytes = DISK_BYTES + (i == 3);
        bad.SectorSize = 512;
        bad.QueueDepth = bad.AckBatchMaxRanges = 32;
        bad.ReadWorkerCount = bad.WriteWorkerCount = 1;
        bad.WriteSlotBytes = sizes[i];
        wcscpy_s(bad.FriendlyName, _countof(bad.FriendlyName), L"YD invalid geometry");
        CHECK(AkCreateDisk(session, &bad, &ops, &test, &disk) == AK_STATUS_INVALID_PARAMETER);
        CHECK(!disk && AkPollResponse(session, &response) == AK_STATUS_NO_MORE_ENTRIES);
    }
    CHECK(CreateSlotDisk(session, &ops, &test, FALSE, &disk));
    drive = OpenMarkedDisk(GENERIC_READ | GENERIC_WRITE, test.Media.Marker, buffer);
    CHECK(drive != INVALID_HANDLE_VALUE);
    for (int i = 0; i < 200 && test.Acquired != test.Released; ++i) Sleep(5);
    CHECK(test.Acquired > 0 && test.Acquired == test.Released);
    for (LONG attempt = 1; attempt <= 4; ++attempt) {
        ULONGLONG start = GetTickCount64();
        BOOL ok = DeviceIoControl(drive, IOCTL_STORAGE_EJECT_MEDIA, NULL, 0, NULL, 0, &bytes, NULL);
        DWORD error = ok ? 0 : GetLastError();
        printf("eject %ld ok=%d error=%lu elapsed_ms=%llu callbacks=%ld late=%ld\n",
               attempt, ok, error, GetTickCount64() - start, test.Media.Stops, test.Late);
        CHECK(test.Media.Stops == attempt && !test.Media.Errors);
        CHECK((ok != FALSE) == (attempt == 4));
        if (attempt == 3) {
            /* The drive must already serve I/O while approval is still late. */
            LARGE_INTEGER offset;
            offset.QuadPart = MARKER_OFFSET;
            CHECK(test.Late == 0 && test.Results == 2);
            CHECK(SetFilePointerEx(drive, offset, NULL, FILE_BEGIN));
            memset(buffer, 0, 4096);
            CHECK(ReadFile(drive, buffer, 4096, &bytes, NULL) && bytes == 4096);
            CHECK(!memcmp(buffer, test.Media.Marker, 4096));
            offset.QuadPart = 3 * MARKER_OFFSET;
            CHECK(SetFilePointerEx(drive, offset, NULL, FILE_BEGIN));
            CHECK(WriteFile(drive, buffer, 4096, &bytes, NULL) && bytes == 4096);
            CHECK(test.Media.AcceptedId && !test.Late);
        }
        if (attempt < 4) CHECK(AkPollResponse(session, &response) == AK_STATUS_NO_MORE_ENTRIES);
    }
    CloseHandle(drive);
    drive = INVALID_HANDLE_VALUE;
    CHECK(AkWaitResponse(session, 8000, &response) == AK_STATUS_SUCCESS);
    CHECK(response.Type == AkResponseDiskRemoved && response.DiskHandle == disk);
    CHECK(test.Media.Committed == 1 && test.Late == 1 && test.Results == 4 && test.Removed == 1);
    CHECK(test.Acquired == test.Released && !test.Media.Errors);
    printf("PASS handoff direct=%ld released=%ld\n", test.Acquired, test.Released);
    result = 0;
cleanup:
    if (drive != INVALID_HANDLE_VALUE) CloseHandle(drive);
    if (session) AkClose(session);
    if (buffer) VirtualFree(buffer, 0, MEM_RELEASE);
    return result;
}

/* Keep one issued fragment inside staging while another worker fails the
   same SRB. Neither the raw write nor Closed may outrun the delayed ACK. */
typedef struct {
    EJECT_TEST Media;
    HANDLE Failed;
    volatile LONG64 Id;
    volatile LONG Returning, Calls, Finished, Errors;
} FRAGMENT_TEST;

static AK_STATUS AK_CALL StageSplit(void* ctx, const AK_WRITE_OP* op, void* slot,
    UINT32 capacity, const void* data, UINT32 length, void** replacement)
{
    FRAGMENT_TEST* test = ctx;
    LONG64 id;
    if (op->OffsetBytes - op->ByteOffsetInWrite != 4 * MARKER_OFFSET)
        return AK_STATUS_UNSUCCESSFUL;
    id = InterlockedCompareExchange64(&test->Id, (LONG64)op->EventId, 0);
    if (op->TotalSeq < 2 || test->Finished || (id && id != (LONG64)op->EventId))
        InterlockedIncrement(&test->Errors);
    if (InterlockedIncrement(&test->Calls) == 1) {
        if (WaitForSingleObject(test->Failed, 2500) != WAIT_OBJECT_0)
            InterlockedIncrement(&test->Errors);
        Sleep(250);
        *replacement = slot;
        InterlockedExchange(&test->Returning, 1);
        return AK_STATUS_SUCCESS;
    }
    SetEvent(test->Failed);
    return AK_STATUS_UNSUCCESSFUL;
}

static void AK_CALL FinishSplit(void* ctx, UINT64 id, AK_STATUS status)
{
    FRAGMENT_TEST* test = ctx;
    if (id != (UINT64)test->Id) return;
    if (status == AK_STATUS_SUCCESS || !test->Returning)
        InterlockedIncrement(&test->Errors);
    InterlockedIncrement(&test->Finished);
}

static int SplitFailure(const AK_OPEN_PARAMS* open)
{
    FRAGMENT_TEST test = {0};
    AK_DISK_OPS ops = {ReadMarker, AllocateSlot, FreeSlot, StageSplit, CheckHandoff, FinishSplit};
    AK_SESSION_HANDLE session = 0;
    AK_DISK_HANDLE disk = 0;
    AK_DISK_PARAMS params = {0};
    AK_RESPONSE response;
    AK_SESSION_STATS stats;
    HANDLE drive = INVALID_HANDLE_VALUE;
    DWORD bytes = 0, size = 256 * 1024;
    BYTE* buffer = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    LARGE_INTEGER offset;
    int result = 1;
    test.Failed = CreateEventW(NULL, TRUE, FALSE, NULL);
    CHECK(buffer && test.Failed);
    CHECK(BCryptGenRandom(NULL, test.Media.Marker, 4096, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0);
    CHECK(AkOpen(open, &session) == AK_STATUS_SUCCESS);
    params.DiskSizeBytes = DISK_BYTES;
    params.SectorSize = 512;
    params.ReadWorkerCount = params.WriteWorkerCount = 2;
    params.QueueDepth = params.AckBatchMaxRanges = 2;
    params.WriteSlotBytes = 65536;
    wcscpy_s(params.FriendlyName, ARRAYSIZE(params.FriendlyName), L"YD split RAM");
    CHECK(AkCreateDisk(session, &params, &ops, &test, &disk) == AK_STATUS_SUCCESS);
    CHECK(AkWaitResponse(session, 5000, &response) == AK_STATUS_SUCCESS &&
          response.Type == AkResponseDiskOnline && response.DiskHandle == disk);
    drive = OpenMarkedDisk(GENERIC_READ | GENERIC_WRITE, test.Media.Marker, buffer);
    CHECK(drive != INVALID_HANDLE_VALUE);
    offset.QuadPart = 4 * MARKER_OFFSET;
    CHECK(SetFilePointerEx(drive, offset, NULL, FILE_BEGIN));
    BOOL ok = WriteFile(drive, buffer, size, &bytes, NULL);
    DWORD error = ok ? 0 : GetLastError();
    printf("split winerr=%lu bytes=%lu id=%lld stages=%ld delayed=%ld\n",
           error, bytes, test.Id, test.Calls, test.Returning);
    CHECK(!ok && !bytes && test.Id && test.Calls >= 2 && test.Returning);
    for (int i = 0; i < 500 && !test.Finished; ++i) Sleep(5);
    CHECK(test.Finished == 1 && !test.Errors);
    CHECK(AkQuerySessionStats(session, &stats) == AK_STATUS_SUCCESS && !stats.ProtocolFailures);
    CloseHandle(drive);
    drive = INVALID_HANDLE_VALUE;
    CHECK(AkRemoveDisk(disk) == AK_STATUS_SUCCESS);
    CHECK(test.Finished == 1 && !test.Errors);
    puts("PASS split failure");
    result = 0;
cleanup:
    if (test.Failed) SetEvent(test.Failed);
    if (drive != INVALID_HANDLE_VALUE) CloseHandle(drive);
    if (session) AkClose(session);
    if (test.Failed) CloseHandle(test.Failed);
    if (buffer) VirtualFree(buffer, 0, MEM_RELEASE);
    return result;
}

static int EjectAfterFailure(const AK_OPEN_PARAMS* open)
{
    EJECT_TEST test = {0};
    AK_DISK_OPS ops = {ReadMarker, AllocateSlot, FreeSlot, StageForEject, CheckHandoff, FinishForEject};
    AK_SESSION_HANDLE session = 0;
    AK_DISK_HANDLE disk = 0;
    AK_RESPONSE response;
    HANDLE drive = INVALID_HANDLE_VALUE;
    BYTE* buffer = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    LARGE_INTEGER offset;
    DWORD bytes;
    int result = 1;

    CHECK(buffer != NULL);
    CHECK(BCryptGenRandom(NULL, test.Marker, sizeof(test.Marker), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0);
    CHECK(AkOpen(open, &session) == AK_STATUS_SUCCESS);
    CHECK(CreateSlotDisk(session, &ops, &test, FALSE, &disk));
    drive = OpenMarkedDisk(GENERIC_READ | GENERIC_WRITE, test.Marker, buffer);
    CHECK(drive != INVALID_HANDLE_VALUE);
    CHECK(DeviceIoControl(drive, IOCTL_DISK_IS_WRITABLE, NULL, 0, NULL, 0, &bytes, NULL));
    offset.QuadPart = 3 * MARKER_OFFSET;
    CHECK(SetFilePointerEx(drive, offset, NULL, FILE_BEGIN));
    BOOL ok = WriteFile(drive, buffer, 4096, &bytes, NULL);
    DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    printf("commit write ok=%d winerr=%lu bytes=%lu event=%lld\n", ok, error, bytes, test.AcceptedId);
    CHECK(ok && bytes == 4096 && test.AcceptedId);
    CHECK(FlushFileBuffers(drive));
    offset.QuadPart = 4 * MARKER_OFFSET;
    CHECK(SetFilePointerEx(drive, offset, NULL, FILE_BEGIN));
    ok = WriteFile(drive, buffer, 4096, &bytes, NULL);
    error = ok ? ERROR_SUCCESS : GetLastError();
    printf("rollback write ok=%d winerr=%lu bytes=%lu event=%lld\n", ok, error, bytes, test.FailedId);
    CHECK(!ok && test.FailedId);
    CHECK(!test.RolledBack);
    CHECK(DeviceIoControl(drive, IOCTL_STORAGE_EJECT_MEDIA, NULL, 0, NULL, 0, &bytes, NULL));
    CloseHandle(drive);
    drive = INVALID_HANDLE_VALUE;
    CHECK(AkWaitResponse(session, 8000, &response) == AK_STATUS_SUCCESS);
    CHECK(response.Type == AkResponseDiskRemoved && response.DiskHandle == disk);
    CHECK(test.Stops && test.Committed == 1 && test.RolledBack == 1 && !test.Errors);
    puts("PASS eject after delayed rollback");
    result = 0;
cleanup:
    if (drive != INVALID_HANDLE_VALUE) CloseHandle(drive);
    if (session) AkClose(session);
    if (buffer) VirtualFree(buffer, 0, MEM_RELEASE);
    return result;
}

typedef struct {
    AK_SESSION_HANDLE session;
    AK_DISK_HANDLE disk;
    AK_STATUS status;
} DISK_CALL;

static DWORD WINAPI RemoveThread(void* context)
{
    DISK_CALL* call = context;
    call->status = AkRemoveDisk(call->disk);
    return 0;
}

static int RaceRemove(AK_DISK_HANDLE disk)
{
    DISK_CALL call = {0, disk, AK_STATUS_UNSUCCESSFUL};
    HANDLE worker = CreateThread(NULL, 0, RemoveThread, &call, 0, NULL);
    AK_STATUS local, loser;

    if (worker == NULL) {
        return 0;
    }
    local = AkRemoveDisk(disk);
    WaitForSingleObject(worker, INFINITE);
    CloseHandle(worker);
    printf("remove race: %08lx / %08lx\n", (ULONG)local, (ULONG)call.status);
    if ((local == AK_STATUS_SUCCESS) == (call.status == AK_STATUS_SUCCESS)) {
        return 0;
    }
    loser = (local == AK_STATUS_SUCCESS) ? call.status : local;
    return loser == AK_STATUS_DEVICE_BUSY || loser == AK_STATUS_NOT_FOUND;
}

static DWORD WINAPI CreateThreadProc(void* context)
{
    DISK_CALL* call = context;
    call->status = CreatePageDisk(call->session, 6, DISK_BYTES, &call->disk, NULL);
    return 0;
}

/* Start closing as soon as the new disk is registered, without waiting for
   its online response. Close must drain any creator that already got in. */
static int HostReopen(const AK_OPEN_PARAMS* open, AK_SESSION_HANDLE* handle);

static int RaceClose(const AK_OPEN_PARAMS* open)
{
    DISK_CALL call = {0};
    AK_SESSION_HANDLE session;
    AK_SESSION_STATE state;
    AK_DISK_STATE disk_state;
    HANDLE worker;
    AK_STATUS query_status;

    if (!HostReopen(open, &session)) return 0;
    call.session = session;
    worker = CreateThread(NULL, 0, CreateThreadProc, &call, 0, NULL);
    if (worker == NULL) {
        AkClose(session);
        return 0;
    }
    while (AkQuerySessionState(session, &state) == AK_STATUS_SUCCESS &&
           state.DiskCount == 0 && WaitForSingleObject(worker, 0) == WAIT_TIMEOUT) {
        SwitchToThread();
    }
    printf("close race: creator in flight=%d\n", WaitForSingleObject(worker, 0) == WAIT_TIMEOUT);
    AkClose(session);
    WaitForSingleObject(worker, INFINITE);
    CloseHandle(worker);
    query_status = AkQuerySessionState(session, &state);
    if (query_status != AK_STATUS_NOT_FOUND) {
        printf("race close: query session status=%08lx\n", (ULONG)query_status);
        return 0;
    }
    if (call.status == AK_STATUS_NOT_FOUND || call.status == AK_STATUS_DELETE_PENDING) {
        return call.disk == 0;
    }
    query_status = AkQueryDiskState(call.disk, &disk_state);
    if (call.status != AK_STATUS_SUCCESS || call.disk == 0 ||
        query_status != AK_STATUS_NOT_FOUND) {
        printf("race close: create status=%08lx disk=%08x query=%08lx\n",
               (ULONG)call.status, call.disk, (ULONG)query_status);
        return 0;
    }
    return 1;
}

static int CreateThree(AK_SESSION_HANDLE session, UINT32 first, AK_DISK_HANDLE disks[3])
{
    AK_RESPONSE response;
    UINT32 i;
    for (i = 0; i < 3; ++i) {
        AK_DISK_STATS stats;
        CHECK(CreatePageDisk(session, first + i, DISK_BYTES, &disks[i], NULL) == AK_STATUS_SUCCESS);
        CHECK(AkWaitResponse(session, 5000, &response) == AK_STATUS_SUCCESS);
        CHECK(response.Type == AkResponseDiskOnline && response.Status == AK_STATUS_SUCCESS);
        CHECK(response.DiskHandle == disks[i] && response.ClientToken == first + i);
        /* 页路径没有读写批次，包含保留字段在内的统计都应覆盖为零。 */
        memset(&stats, 0xa5, sizeof(stats));
        CHECK(AkQueryDiskStats(disks[i], &stats) == AK_STATUS_SUCCESS);
        CHECK(!stats.ReadSlotPosts && !stats.ReadSlotCompletions && !stats.ReadAckCommands);
        CHECK(!stats.WriteSlotPosts && !stats.WriteSlotCompletions && !stats.WriteAckFlushes);
        CHECK(!stats.WriteAckRanges && !stats.WriteAckRangeFailures);
    }
    return 1;
cleanup:
    return 0;
}

/* Match each removal to its generation, independent of notification order. */
static int WaitRemovedThree(AK_SESSION_HANDLE session, UINT32 first, const AK_DISK_HANDLE disks[3])
{
    AK_RESPONSE response;
    UINT32 i, removed = 0;
    for (i = 0; i < 3; ++i) {
        UINT32 index;
        CHECK(AkWaitResponse(session, 5000, &response) == AK_STATUS_SUCCESS);
        CHECK(response.Type == AkResponseDiskRemoved && response.Status == AK_STATUS_SUCCESS);
        index = response.ClientToken - first;
        CHECK(index < 3 && response.DiskHandle == disks[index]);
        CHECK((removed & (1u << index)) == 0);
        removed |= 1u << index;
    }
    return 1;
cleanup:
    return 0;
}

/* Only this test host chooses to retry. Each AkOpen must return independently. */
static int HostReopen(const AK_OPEN_PARAMS* open, AK_SESSION_HANDLE* handle)
{
    ULONGLONG start = GetTickCount64(), slowest = 0;
    DWORD busy = 0;
    for (;;) {
        ULONGLONG before = GetTickCount64();
        AK_STATUS status = AkOpen(open, handle);
        ULONGLONG cost = GetTickCount64() - before;
        if (cost > slowest) slowest = cost;
        if (status != AK_STATUS_DEVICE_BUSY) {
            printf("host busy=%lu max_open_ms=%llu reopen_ms=%llu\n",
                   busy, slowest, GetTickCount64() - start);
            return status == AK_STATUS_SUCCESS && *handle != 0;
        }
        if (*handle || cost > 2000 || GetTickCount64() - start > 30000) return 0;
        ++busy;
        Sleep(50);
    }
}

/* Report elapsed time without making the test depend on PnP scheduling. */
static int MultiDiskClose(const AK_OPEN_PARAMS* open)
{
    AK_SESSION_HANDLE session = 0, other = 0;
    AK_DISK_HANDLE retired[3] = {0}, live[3] = {0};
    AK_DISK_STATE state;
    UINT32 i;
    UINT64 started;
    int result = 1;

    CHECK(AkOpen(open, &session) == AK_STATUS_SUCCESS);
    CHECK(AkOpen(open, &other) == AK_STATUS_SHARING_VIOLATION && other == 0);
    CHECK(CreateThree(session, 1, retired));
    started = GetTickCount64();
    CHECK(AkRemoveAllDisks(session) == AK_STATUS_SUCCESS);
    printf("remove-all disks=3 elapsed_ms=%llu\n", GetTickCount64() - started);
    CHECK(WaitRemovedThree(session, 1, retired));
    for (i = 0; i < _countof(retired); ++i) {
        CHECK(AkQueryDiskState(retired[i], &state) == AK_STATUS_NOT_FOUND);
    }

    CHECK(CreateThree(session, 4, live));
    for (i = 0; i < _countof(live); ++i) {
        CHECK(AkQueryDiskState(retired[i], &state) == AK_STATUS_NOT_FOUND);
        CHECK(AkQueryDiskState(live[i], &state) == AK_STATUS_SUCCESS);
    }
    LARGE_INTEGER frequency, begin, end;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&begin);
    AkClose(session);
    session = 0;
    QueryPerformanceCounter(&end);
    printf("close disks=3 elapsed_ms=%.3f\n", 1000.0 * (end.QuadPart - begin.QuadPart) / frequency.QuadPart);
    for (i = 0; i < _countof(live); ++i) {
        CHECK(AkQueryDiskState(live[i], &state) == AK_STATUS_NOT_FOUND);
    }
    CHECK(HostReopen(open, &other));
    result = 0;
    puts("PASS multi-disk close");
cleanup:
    if (session) AkClose(session);
    if (other) AkClose(other);
    return result;
}

typedef struct {
    AK_SESSION_HANDLE Session;
    BOOLEAN Notice;
    volatile LONG* Ready;
} WAIT_CALL;

static DWORD WINAPI WaitThread(void* context)
{
    WAIT_CALL* call = context;
    AK_RESPONSE response;
    AK_SESSION_NOTICE notice;
    InterlockedIncrement(call->Ready);
    return (DWORD)(call->Notice
        ? AkWaitSessionNotice(call->Session, INFINITE, &notice)
        : AkWaitResponse(call->Session, INFINITE, &response));
}

static DWORD WINAPI CloseThread(void* context)
{
    AkClose(*(AK_SESSION_HANDLE*)context);
    return 0;
}

typedef struct {
    EJECT_TEST Media;
    HANDLE Entered, Release;
    volatile LONG Returned, Results;
    UINT32 Attempt;
} BLOCKED_STOP;

static AK_EVENT_RESULT AK_CALL HoldStop(void* ctx, const AK_DISK_EVENT* event)
{
    BLOCKED_STOP* stop = ctx;
    if (event->Type == AkDiskEventStopRequest) {
        stop->Attempt = event->Flags;
        InterlockedIncrement(&stop->Media.Stops);
        SetEvent(stop->Entered);
        if (WaitForSingleObject(stop->Release, 8000) != WAIT_OBJECT_0)
            InterlockedIncrement(&stop->Media.Errors);
        InterlockedIncrement(&stop->Returned);
    } else if (event->Type == AkDiskEventStopResult) {
        if (!stop->Returned || event->Flags != stop->Attempt || event->Status == AK_STATUS_SUCCESS)
            InterlockedIncrement(&stop->Media.Errors);
        InterlockedIncrement(&stop->Results);
    }
    return AkEventHandled;
}

static DWORD WINAPI RequestEject(void* context)
{
    DWORD bytes;
    return DeviceIoControl((HANDLE)context, IOCTL_STORAGE_EJECT_MEDIA, NULL, 0, NULL, 0,
                           &bytes, NULL) ? ERROR_SUCCESS : GetLastError();
}

/* KMDF can cancel the pending decision while the host is still in on_event.
   AkClose must join that callback before the host can release disk_ctx. */
static int CloseDuringStop(const AK_OPEN_PARAMS* open)
{
    BLOCKED_STOP stop = {0};
    AK_DISK_OPS ops = {ReadMarker, AllocateSlot, FreeSlot, RejectWrite, HoldStop, FinishWrite};
    AK_SESSION_HANDLE session = 0;
    AK_DISK_HANDLE disk = 0;
    AK_SESSION_STATE state;
    HANDLE drive = INVALID_HANDLE_VALUE, eject = NULL, closer = NULL;
    BYTE* buffer = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    DWORD code;
    UINT64 start;
    int result = 1;

    stop.Entered = CreateEventW(NULL, TRUE, FALSE, NULL);
    stop.Release = CreateEventW(NULL, TRUE, FALSE, NULL);
    CHECK(buffer && stop.Entered && stop.Release);
    CHECK(BCryptGenRandom(NULL, stop.Media.Marker, 4096, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0);
    AK_STATUS status = AkOpen(open, &session);
    if (status != AK_STATUS_SUCCESS) fprintf(stderr, "close-stop open=%08lx\n", (ULONG)status);
    CHECK(status == AK_STATUS_SUCCESS);
    CHECK(CreateSlotDisk(session, &ops, &stop, FALSE, &disk));
    drive = OpenMarkedDisk(GENERIC_READ | GENERIC_WRITE, stop.Media.Marker, buffer);
    CHECK(drive != INVALID_HANDLE_VALUE);
    eject = CreateThread(NULL, 0, RequestEject, drive, 0, NULL);
    CHECK(eject && WaitForSingleObject(stop.Entered, 5000) == WAIT_OBJECT_0);
    closer = CreateThread(NULL, 0, CloseThread, &session, 0, NULL);
    CHECK(closer);
    start = GetTickCount64();
    do {
        CHECK(AkQuerySessionState(session, &state) == AK_STATUS_SUCCESS);
        CHECK(GetTickCount64() - start < 2000);
        SwitchToThread();
    } while (state.Lifecycle != AkStateClosing);
    CHECK(WaitForSingleObject(closer, 100) == WAIT_TIMEOUT && !stop.Returned);
    CHECK(SetEvent(stop.Release));
    CHECK(WaitForSingleObject(closer, 5000) == WAIT_OBJECT_0 && stop.Returned == 1);
    CHECK(WaitForSingleObject(eject, 5000) == WAIT_OBJECT_0);
    CHECK(GetExitCodeThread(eject, &code) && code != ERROR_SUCCESS);
    CHECK(stop.Media.Stops == 1 && stop.Results == 1 && !stop.Media.Errors);
    printf("PASS close during stop eject_winerr=%lu\n", code);
    result = 0;
cleanup:
    if (stop.Release) SetEvent(stop.Release);
    if (closer) {
        WaitForSingleObject(closer, INFINITE);
        CloseHandle(closer);
    } else if (session) AkClose(session);
    if (eject) {
        WaitForSingleObject(eject, INFINITE);
        CloseHandle(eject);
    }
    if (drive != INVALID_HANDLE_VALUE) CloseHandle(drive);
    if (stop.Release) CloseHandle(stop.Release);
    if (stop.Entered) CloseHandle(stop.Entered);
    if (buffer) VirtualFree(buffer, 0, MEM_RELEASE);
    return result;
}

static int CloseWithWaiters(const AK_OPEN_PARAMS* open)
{
    AK_SESSION_HANDLE session = 0;
    AK_RESPONSE response;
    AK_SESSION_NOTICE notice;
    WAIT_CALL calls[8];
    HANDLE threads[8] = {0}, closer = NULL;
    volatile LONG ready = 0;
    DWORD i, code;
    int result = 1;

    CHECK(AkOpen(open, &session) == AK_STATUS_SUCCESS);
    CHECK(AkPollResponse(session, &response) == AK_STATUS_NO_MORE_ENTRIES);
    CHECK(AkWaitResponse(session, 0, &response) == AK_STATUS_TIMEOUT);
    CHECK(AkPollSessionNotice(session, &notice) == AK_STATUS_NO_MORE_ENTRIES);
    CHECK(AkWaitSessionNotice(session, 0, &notice) == AK_STATUS_TIMEOUT);
    for (i = 0; i < ARRAYSIZE(threads); ++i) {
        calls[i].Session = session;
        calls[i].Notice = (BOOLEAN)(i % 2);
        calls[i].Ready = &ready;
        threads[i] = CreateThread(NULL, 0, WaitThread, &calls[i], 0, NULL);
        CHECK(threads[i] != NULL);
    }
    while (InterlockedCompareExchange(&ready, 0, 0) != ARRAYSIZE(threads)) SwitchToThread();
    closer = CreateThread(NULL, 0, CloseThread, &session, 0, NULL);
    CHECK(closer != NULL);
    AkClose(session);
    CHECK(WaitForSingleObject(closer, 5000) == WAIT_OBJECT_0);
    CHECK(WaitForMultipleObjects(ARRAYSIZE(threads), threads, TRUE, 5000) == WAIT_OBJECT_0);
    for (i = 0; i < ARRAYSIZE(threads); ++i) {
        CHECK(GetExitCodeThread(threads[i], &code) && code == (DWORD)AK_STATUS_NOT_FOUND);
    }
    CHECK(AkPollResponse(session, &response) == AK_STATUS_NOT_FOUND);
    result = 0;
    puts("PASS close with 8 waiters");
cleanup:
    if (session) AkClose(session);
    if (closer) {
        WaitForSingleObject(closer, INFINITE);
        CloseHandle(closer);
    }
    for (i = 0; i < ARRAYSIZE(threads); ++i) {
        if (threads[i]) {
            WaitForSingleObject(threads[i], INFINITE);
            CloseHandle(threads[i]);
        }
    }
    return result;
}

typedef struct {
    const AK_OPEN_PARAMS* Params;
    AK_SESSION_HANDLE Handle;
    AK_STATUS Status;
} OPEN_CALL;

static DWORD WINAPI ReopenSessionThread(void* context)
{
    OPEN_CALL* call = context;
    call->Status = AkOpen(call->Params, &call->Handle);
    return 0;
}

/* Caller already verified the capacity and random marker on this handle.
   A failed first write is evidence. Never retry it. */
static int WriteReadback(HANDLE drive, BYTE* buffer)
{
    BYTE marker[4096];
    DWORD bytes;
    LARGE_INTEGER offset;
    offset.QuadPart = 2 * MARKER_OFFSET;
    CHECK(DeviceIoControl(drive, IOCTL_DISK_IS_WRITABLE, NULL, 0, NULL, 0, &bytes, NULL));
    CHECK(BCryptGenRandom(NULL, marker, sizeof(marker), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0);
    memcpy(buffer, marker, sizeof(marker));
    CHECK(SetFilePointerEx(drive, offset, NULL, FILE_BEGIN));
    if (!WriteFile(drive, buffer, sizeof(marker), &bytes, NULL)) {
        fprintf(stderr, "first write failed winerr=%lu\n", GetLastError());
        goto cleanup;
    }
    CHECK(bytes == sizeof(marker));
    memset(buffer, 0, sizeof(marker));
    CHECK(SetFilePointerEx(drive, offset, NULL, FILE_BEGIN));
    CHECK(ReadFile(drive, buffer, sizeof(marker), &bytes, NULL) && bytes == sizeof(marker));
    CHECK(memcmp(marker, buffer, sizeof(marker)) == 0);
    return 1;
cleanup:
    return 0;
}

static int CheckMarker(HANDLE drive, const BYTE* marker, BYTE* buffer)
{
    LARGE_INTEGER offset;
    DWORD bytes;
    offset.QuadPart = MARKER_OFFSET;
    return SetFilePointerEx(drive, offset, NULL, FILE_BEGIN) &&
        ReadFile(drive, buffer, 4096, &bytes, NULL) && bytes == 4096 &&
        memcmp(marker, buffer, 4096) == 0;
}

/* The controller records the actual transition externally. The marker file
   releases the checks after resume without using guest wall time as proof. */
static int PowerCycle(const AK_OPEN_PARAMS* open)
{
    EJECT_TEST slot = {0};
    AK_DISK_OPS ops = {ReadMarker, AllocateSlot, FreeSlot, RejectWrite, OnEvent, FinishWrite};
    AK_SESSION_HANDLE session = 0;
    AK_DISK_HANDLE pageDisk = 0, slotDisk = 0;
    AK_SESSION_STATE before, after;
    AK_SESSION_STATS stats, resumed;
    AK_RESPONSE response;
    HANDLE page = INVALID_HANDLE_VALUE, slots = INVALID_HANDLE_VALUE;
    BYTE marker[4096], written[4096];
    BYTE* buffer = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    WCHAR signal[64];
    UINT64 start;
    int result = 1;

    swprintf_s(signal, ARRAYSIZE(signal), L"resume-%lu", GetCurrentProcessId());
    CHECK(GetFileAttributesW(signal) == INVALID_FILE_ATTRIBUTES);
    CHECK(buffer != NULL);
    CHECK(BCryptGenRandom(NULL, marker, sizeof(marker), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0);
    CHECK(BCryptGenRandom(NULL, slot.Marker, sizeof(slot.Marker), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0);
    CHECK(AkOpen(open, &session) == AK_STATUS_SUCCESS);
    CHECK(CreatePageDisk(session, 66, DISK_BYTES, &pageDisk, marker) == AK_STATUS_SUCCESS);
    CHECK(AkWaitResponse(session, 5000, &response) == AK_STATUS_SUCCESS &&
          response.Type == AkResponseDiskOnline && response.DiskHandle == pageDisk);
    CHECK(CreateSlotDisk(session, &ops, &slot, TRUE, &slotDisk));
    page = OpenMarkedDisk(GENERIC_READ | GENERIC_WRITE, marker, buffer);
    slots = OpenMarkedDisk(GENERIC_READ, slot.Marker, buffer);
    CHECK(page != INVALID_HANDLE_VALUE && slots != INVALID_HANDLE_VALUE);
    CHECK(WriteReadback(page, buffer));
    memcpy(written, buffer, sizeof(written));
    CHECK(AkQuerySessionState(session, &before) == AK_STATUS_SUCCESS && before.DiskCount == 2);
    printf("power ready session=%llu signal=%ls\n", before.SessionId, signal);
    fflush(stdout);
    start = GetTickCount64();
    while (GetFileAttributesW(signal) == INVALID_FILE_ATTRIBUTES) {
        CHECK(GetTickCount64() - start < 300000);
        Sleep(100);
    }
    CHECK(AkQuerySessionStats(session, &stats) == AK_STATUS_SUCCESS);
    CHECK(CheckMarker(slots, slot.Marker, buffer));
    CHECK(CheckMarker(page, marker, buffer));
    {
        LARGE_INTEGER offset;
        DWORD bytes;
        offset.QuadPart = 2 * MARKER_OFFSET;
        CHECK(SetFilePointerEx(page, offset, NULL, FILE_BEGIN));
        CHECK(ReadFile(page, buffer, sizeof(written), &bytes, NULL) && bytes == sizeof(written));
        CHECK(memcmp(buffer, written, sizeof(written)) == 0);
    }
    CHECK(WriteReadback(page, buffer));
    Sleep(11000); /* Cross a full watchdog interval on the resumed guest. */
    CHECK(AkQuerySessionState(session, &after) == AK_STATUS_SUCCESS && after.DiskCount == 2 &&
          after.SessionId == before.SessionId && after.HeartbeatRunning && after.TransportReady &&
          after.Lifecycle == AkStateRunning);
    CHECK(AkQuerySessionStats(session, &resumed) == AK_STATUS_SUCCESS &&
          resumed.HeartbeatSent > stats.HeartbeatSent && !resumed.ProtocolFailures && !resumed.CommandFailures);
    CHECK(CheckMarker(slots, slot.Marker, buffer) && CheckMarker(page, marker, buffer));
    printf("session=%llu resumed heartbeats=%llu\n", after.SessionId, resumed.HeartbeatSent - stats.HeartbeatSent);
    CloseHandle(page);
    CloseHandle(slots);
    page = slots = INVALID_HANDLE_VALUE;
    AkClose(session);
    session = 0;
    CHECK(HostReopen(open, &session));
    puts("PASS power");
    result = 0;
cleanup:
    if (page != INVALID_HANDLE_VALUE) CloseHandle(page);
    if (slots != INVALID_HANDLE_VALUE) CloseHandle(slots);
    if (session) AkClose(session);
    if (buffer) VirtualFree(buffer, 0, MEM_RELEASE);
    return result;
}

static DWORD WINAPI SweepThread(void* context)
{
    DISK_CALL* call = context;
    call->status = AkRemoveAllDisks(call->session);
    return 0;
}

static int CloseDuringRemove(const AK_OPEN_PARAMS* open, BOOLEAN all)
{
    DISK_CALL call = {0};
    AK_DISK_STATE state;
    HANDLE thread = NULL;
    UINT64 start;
    int result = 1;
    CHECK(HostReopen(open, &call.session));
    CHECK(CreatePageDisk(call.session, 78, DISK_BYTES, &call.disk, NULL) == AK_STATUS_SUCCESS);
    thread = CreateThread(NULL, 0, all ? SweepThread : RemoveThread, &call, 0, NULL);
    CHECK(thread != NULL);
    Sleep(50);
    printf("remove all=%u in_flight=%d\n", all, WaitForSingleObject(thread, 0) == WAIT_TIMEOUT);
    start = GetTickCount64();
    AkClose(call.session);
    CHECK(WaitForSingleObject(thread, 3000) == WAIT_OBJECT_0);
    printf("elapsed_ms=%llu status=%08lx\n", GetTickCount64() - start, (ULONG)call.status);
    CHECK(call.status == AK_STATUS_SUCCESS || call.status == AK_STATUS_DELETE_PENDING);
    CHECK(AkQueryDiskState(call.disk, &state) == AK_STATUS_NOT_FOUND);
    result = 0;
cleanup:
    if (thread) {
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
    } else if (call.session) AkClose(call.session);
    return result;
}

/* This process has never allocated a disk in --reopen-multi. Its first
   handle deliberately reuses the dead process's first disk identity. */
static int VerifyReplacement(AK_SESSION_HANDLE session)
{
    BYTE marker[4096];
    BYTE* buffer = VirtualAlloc(NULL, sizeof(marker), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    AK_DISK_HANDLE disk = 0;
    AK_RESPONSE response;
    AK_DISK_STATE state;
    HANDLE drive = INVALID_HANDLE_VALUE;
    ULONGLONG start = GetTickCount64();
    int ok = 0;

    CHECK(buffer != NULL);
    CHECK(BCryptGenRandom(NULL, marker, sizeof(marker), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0);
    CHECK(CreatePageDisk(session, 77, DISK_BYTES, &disk, marker) == AK_STATUS_SUCCESS);
    CHECK(AkWaitResponse(session, 5000, &response) == AK_STATUS_SUCCESS);
    CHECK(response.Type == AkResponseDiskOnline && response.DiskHandle == disk &&
          response.ClientToken == 77 && response.Status == AK_STATUS_SUCCESS);
    printf("replacement online_ms=%llu\n", GetTickCount64() - start);
    drive = OpenMarkedDisk(GENERIC_READ | GENERIC_WRITE, marker, buffer);
    CHECK(drive != INVALID_HANDLE_VALUE);
    printf("replacement read_ms=%llu\n", GetTickCount64() - start);
    CHECK(WriteReadback(drive, buffer));
    printf("replacement write_readback_ms=%llu\n", GetTickCount64() - start);
    CHECK(AkQueryDiskState(disk, &state) == AK_STATUS_SUCCESS);
    ok = 1;
cleanup:
    if (drive != INVALID_HANDLE_VALUE) CloseHandle(drive);
    if (buffer != NULL) VirtualFree(buffer, 0, MEM_RELEASE);
    if (disk && AkRemoveDisk(disk) != AK_STATUS_SUCCESS) ok = 0;
    return ok;
}

/* Wait on the process handle, then race two callers without a grace period.
   Keep the winning session open until the other caller has returned. */
static int ReopenAfterExit(const AK_OPEN_PARAMS* open, const WCHAR* mode)
{
    WCHAR path[MAX_PATH], command[2 * MAX_PATH];
    STARTUPINFOW startup = { sizeof(startup) };
    PROCESS_INFORMATION process = {0};
    OPEN_CALL first = {open}, second = {open};
    HANDLE contender = NULL;
    ULONGLONG start;
    DWORD code, length;
    int result = 1;

    length = GetModuleFileNameW(NULL, path, ARRAYSIZE(path));
    CHECK(length && length < ARRAYSIZE(path));
    CHECK(swprintf_s(command, ARRAYSIZE(command), L"\"%ls\" %ls", path, mode) > 0);
    CHECK(CreateProcessW(path, command, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                         NULL, NULL, &startup, &process));
    CHECK(WaitForSingleObject(process.hProcess, 30000) == WAIT_OBJECT_0);
    CHECK(GetExitCodeProcess(process.hProcess, &code) && code == 33);
    start = GetTickCount64();
    contender = CreateThread(NULL, 0, ReopenSessionThread, &first, 0, NULL);
    CHECK(contender != NULL);
    ReopenSessionThread(&second);
    CHECK(WaitForSingleObject(contender, 3000) == WAIT_OBJECT_0);
    printf("%ls reopen=%08lx/%08lx elapsed_ms=%llu\n", mode,
           (ULONG)first.Status, (ULONG)second.Status, GetTickCount64() - start);
    CHECK(GetTickCount64() - start < 3000);
    CHECK((first.Status == AK_STATUS_SUCCESS && first.Handle) ||
          ((first.Status == AK_STATUS_DEVICE_BUSY || first.Status == AK_STATUS_SHARING_VIOLATION) &&
           !first.Handle));
    CHECK((second.Status == AK_STATUS_SUCCESS && second.Handle) ||
          ((second.Status == AK_STATUS_DEVICE_BUSY || second.Status == AK_STATUS_SHARING_VIOLATION) &&
           !second.Handle));
    CHECK(!first.Handle || !second.Handle);
    if (!first.Handle && !second.Handle) {
        CHECK(first.Status == AK_STATUS_DEVICE_BUSY && second.Status == AK_STATUS_DEVICE_BUSY);
        CHECK(HostReopen(open, &first.Handle));
    }
    if (wcscmp(mode, L"--exit-multi") == 0) {
        CHECK(VerifyReplacement(first.Handle ? first.Handle : second.Handle));
    }
    result = 0;
cleanup:
    if (contender) {
        WaitForSingleObject(contender, INFINITE);
        CloseHandle(contender);
    }
    if (first.Handle) AkClose(first.Handle);
    if (second.Handle) AkClose(second.Handle);
    if (process.hThread) CloseHandle(process.hThread);
    if (process.hProcess) CloseHandle(process.hProcess);
    return result;
}

static void AK_CALL LogClose(void* context, INT level, const char* text)
{
    if (strncmp(text, "close ", 6) == 0) puts(text);
}

int main(int argc, char** argv)
{
    AK_OPEN_PARAMS open = {64, 64, LogClose};
    AK_SESSION_HANDLE session = 0;
    AK_SESSION_STATE state;
    AK_DISK_STATE disk_state;
    AK_DISK_HANDLE disks[3] = {0};
    UINT32 i;
    int result = 1;

    CHECK(SetEnvironmentVariableW(L"YUMEDISK_AK_PROBE", L"1"));
    if (argc == 2 && strcmp(argv[1], "--missing") == 0) {
        AK_COMPONENT_VERSIONS versions;
        ULONGLONG start = GetTickCount64();
        AK_SESSION_HANDLE missing = 1;
        AK_STATUS status = AkOpen(&open, &missing);
        DWORD error = GetLastError();
        CHECK(status == AK_STATUS_NOT_FOUND && !missing && error != ERROR_SUCCESS);
        CHECK(AkQueryComponentVersions(&versions) == status && GetLastError() == error);
        printf("missing win32=%lu open_and_query_ms=%llu\n", error, GetTickCount64() - start);
        CHECK(GetTickCount64() - start < 2000);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--reopen-multi") == 0) {
        return ReopenAfterExit(&open, L"--exit-multi");
    }
    if (argc == 2 && strcmp(argv[1], "--reopen") == 0) {
        AK_COMPONENT_VERSIONS versions;
        CHECK(AkQueryComponentVersions(&versions) == AK_STATUS_SUCCESS);
        CHECK(AkOpen(&open, &session) == AK_STATUS_SUCCESS);
        CHECK(AkQueryComponentVersions(&versions) == AK_STATUS_SHARING_VIOLATION);
        AkClose(session);
        session = 0;
        CHECK(ReopenAfterExit(&open, L"--exit-idle") == 0);
        CHECK(ReopenAfterExit(&open, L"--exit-with-batches") == 0);
        CHECK(ReopenAfterExit(&open, L"--exit-on-stop") == 0);
        CHECK(ReopenAfterExit(&open, L"--exit-on-slot-stop") == 0);
        puts("PASS reopen");
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--handoff") == 0) {
        return Handoff(&open);
    }
    if (argc == 2 && strcmp(argv[1], "--split-failure") == 0) return SplitFailure(&open);
    if (argc == 2 && strcmp(argv[1], "--eject-after-failure") == 0) {
        return EjectAfterFailure(&open);
    }
    if (argc == 2 && strcmp(argv[1], "--exit-on-stop") == 0) {
        return ExitOnStop(&open, FALSE);
    }
    if (argc == 2 && strcmp(argv[1], "--exit-on-slot-stop") == 0) {
        return ExitOnStop(&open, TRUE);
    }
    if (argc == 2 && strcmp(argv[1], "--exit-idle") == 0) {
        return ExitIdle(&open, 0);
    }
    if (argc == 2 && strcmp(argv[1], "--exit-with-batches") == 0) {
        return ExitIdle(&open, 1);
    }
    if (argc == 2 && strcmp(argv[1], "--exit-multi") == 0) {
        CHECK(AkOpen(&open, &session) == AK_STATUS_SUCCESS);
        CHECK(CreateThree(session, 10, disks));
        ExitWithoutClose();
    }
    if (argc == 2 && strcmp(argv[1], "--close-stop") == 0) return CloseDuringStop(&open);
    if (argc == 2 && strcmp(argv[1], "--power") == 0) return PowerCycle(&open);
    if (argc == 2 && strcmp(argv[1], "--close-remove") == 0) {
        return CloseDuringRemove(&open, FALSE) || CloseDuringRemove(&open, TRUE);
    }
    if (argc == 2 && strcmp(argv[1], "--multi") == 0) {
        return MultiDiskClose(&open);
    }
    if (argc == 2 && strcmp(argv[1], "--waiters") == 0) {
        for (i = 0; i < 25; ++i) {
            if (CloseWithWaiters(&open)) return 1;
        }
        return 0;
    }
    CHECK(argc == 1);
    CHECK(CloseWithWaiters(&open) == 0);
    CHECK(AkOpen(&open, &session) == AK_STATUS_SUCCESS);
    /* A real section, too small for the disk, reaches driver-side validation. */
    disks[0] = 1;
    CHECK(CreatePageDisk(session, 1, 4096, &disks[0], NULL) != AK_STATUS_SUCCESS);
    CHECK(disks[0] == 0);
    CHECK(AkQuerySessionState(session, &state) == AK_STATUS_SUCCESS && state.DiskCount == 0);

    CHECK(CreateThree(session, 2, disks));
    CHECK(AkQuerySessionState(session, &state) == AK_STATUS_SUCCESS && state.DiskCount == 3);
    CHECK(RaceRemove(disks[0]));
    CHECK(AkRemoveDisk(disks[0]) == AK_STATUS_NOT_FOUND);
    CHECK(AkRemoveAllDisks(session) == AK_STATUS_SUCCESS);
    CHECK(WaitRemovedThree(session, 2, disks));
    CHECK(AkQuerySessionState(session, &state) == AK_STATUS_SUCCESS && state.DiskCount == 0);

    /* Reuse the session and check retired handles while a new disk is live. */
    {
        AK_DISK_HANDLE live = 0;
        CHECK(CreatePageDisk(session, 5, DISK_BYTES, &live, NULL) == AK_STATUS_SUCCESS);
        for (i = 0; i < 3; ++i) {
            CHECK(AkQueryDiskState(disks[i], &disk_state) == AK_STATUS_NOT_FOUND);
        }
        AkClose(session);
        CHECK(AkQueryDiskState(live, &disk_state) == AK_STATUS_NOT_FOUND);
        CHECK(AkQuerySessionState(session, &state) == AK_STATUS_NOT_FOUND);
        session = 0;
    }
    CHECK(RaceClose(&open));
    result = 0;
    puts("PASS lifecycle");
cleanup:
    if (session != 0) {
        AkClose(session);
    }
    return result;
}
