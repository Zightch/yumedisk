#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <mutex>
#include <vector>

#include "../AppKernel/include/appkernel.h"

static const UINT32 kSectorSize = 512;
static const UINT64 kDiskBytes = 1ull << 30;
static const UINT32 kWriteSlotBytes = 1u << 20;
static const UINT32 kQueueDepth = 128;
static const UINT16 kReadWorkers = 8;
static const UINT16 kWriteWorkers = 8;
static const UINT32 kAckBatchRanges = 64;

enum class ProbePath {
    Slot,
    Page
};

struct LeaseRange {
    UINT64 Offset;
    UINT32 Length;
    bool IsWrite;
};

struct ProbeContext {
    ProbePath path = ProbePath::Slot;
    unsigned char* backing = nullptr;
    /* Page path only: the pagefile-backed section handed to AkCreateDisk. */
    HANDLE mediaSection = NULL;
    HANDLE stopEvent = NULL;
    /* Optional one-shot delay for the first StopRequest ack. Zero keeps the
       original immediate-ack behaviour. */
    UINT32 ackDelayMs = 0;
    volatile LONG firstStopDelayPending = 1;
    std::mutex leaseLock;
    std::vector<LeaseRange> leases;
    std::atomic<UINT64> readCalls{0};
    std::atomic<UINT64> writeCalls{0};
    std::atomic<UINT64> readBytes{0};
    std::atomic<UINT64> writeBytes{0};
    std::atomic<UINT64> readSourceCalls{0};
    std::atomic<UINT64> writeTargetCalls{0};
    std::atomic<UINT64> readLeaseReleases{0};
    std::atomic<UINT64> writeLeaseReleases{0};
    std::atomic<UINT64> leaseConflicts{0};
    std::atomic<UINT64> stopRequests{0};
    std::atomic<UINT64> stopHandled{0};
    std::atomic<UINT64> stopResults{0};
    std::atomic<UINT64> stopCommitted{0};
    std::atomic<UINT64> stopFailed{0};
    std::atomic<UINT32> lastStopAttempt{0};
    std::atomic<UINT64> delayedAcks{0};
    std::atomic<UINT64> deviceRemoved{0};
    std::atomic<UINT64> writeFinished{0};
    std::atomic<UINT64> writeFinishedFailures{0};
    std::atomic<UINT64> callbackErrors{0};
};

struct ProbeRuntime {
    ProbeContext context;
    AK_SESSION_HANDLE session = 0;
    AK_DISK_HANDLE disk = 0;
    HANDLE stopEvent = NULL;
    HANDLE responseThread = NULL;
    AK_STATUS (AK_CALL* waitResponse)(AK_SESSION_HANDLE, DWORD, AK_RESPONSE*) = nullptr;
    std::atomic<UINT64> onlineResponses{0};
    std::atomic<UINT64> removedResponses{0};
    std::atomic<UINT64> responseErrors{0};
};

using AkOpenFn = AK_STATUS (AK_CALL*)(const AK_OPEN_PARAMS*, AK_SESSION_HANDLE*);
using AkCloseFn = VOID (AK_CALL*)(AK_SESSION_HANDLE);
using AkCreateDiskFn = AK_STATUS (AK_CALL*)(AK_SESSION_HANDLE, const AK_DISK_PARAMS*, const AK_DISK_OPS*, void*, AK_DISK_HANDLE*);
using AkRemoveDiskFn = AK_STATUS (AK_CALL*)(AK_DISK_HANDLE);
using AkQueryDiskStatsFn = AK_STATUS (AK_CALL*)(AK_DISK_HANDLE, AK_DISK_STATS*);
using AkWaitResponseFn = AK_STATUS (AK_CALL*)(AK_SESSION_HANDLE, DWORD, AK_RESPONSE*);

static ProbeRuntime* gRuntime = nullptr;

static const wchar_t* PathName(ProbePath path)
{
    return path == ProbePath::Page ? L"page" : L"slot";
}

static void AK_CALL ProbeLog(void* logCtx, INT level, const char* text)
{
    (void)logCtx;
    if (level >= 3 && text != nullptr) {
        fprintf(stderr, "[AppKernel][%d] %s\n", level, text);
    }
}

static bool RangeWithinDisk(const AK_READ_OP* operation)
{
    return operation->OffsetBytes <= kDiskBytes &&
        operation->DataLength <= kDiskBytes - operation->OffsetBytes;
}

static bool RangeWithinDisk(const AK_WRITE_OP* operation)
{
    return operation->OffsetBytes <= kDiskBytes &&
        operation->DataLength <= kDiskBytes - operation->OffsetBytes;
}

static bool HasOverlappingLease(
    const ProbeContext* context,
    UINT64 offset,
    UINT32 length,
    bool writeLease)
{
    for (const LeaseRange& lease : context->leases) {
        if (lease.IsWrite != writeLease) {
            continue;
        }
        if (offset < lease.Offset + lease.Length &&
            lease.Offset < offset + length) {
            return true;
        }
    }
    return false;
}

static void AddLease(
    ProbeContext* context,
    UINT64 offset,
    UINT32 length,
    bool writeLease)
{
    LeaseRange lease{};
    lease.Offset = offset;
    lease.Length = length;
    lease.IsWrite = writeLease;
    context->leases.push_back(lease);
}

static void RemoveLeases(
    ProbeContext* context,
    UINT32 leaseCount,
    bool writeLease)
{
    UINT32 removed = 0;
    for (auto entry = context->leases.begin();
         entry != context->leases.end() && removed < leaseCount;) {
        if (entry->IsWrite == writeLease) {
            entry = context->leases.erase(entry);
            removed++;
        } else {
            ++entry;
        }
    }

    if (removed != leaseCount) {
        context->callbackErrors.fetch_add(1, std::memory_order_relaxed);
    }
}

static AK_STATUS AK_CALL ProbeRead(
    void* diskContext,
    const AK_READ_OP* operation,
    void* outputBuffer,
    UINT32* outputLength)
{
    auto* context = static_cast<ProbeContext*>(diskContext);
    if (context == nullptr || operation == nullptr || outputBuffer == nullptr || outputLength == nullptr) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (!RangeWithinDisk(operation)) {
        context->callbackErrors.fetch_add(1, std::memory_order_relaxed);
        *outputLength = 0;
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (operation->DataLength != 0) {
        memcpy(outputBuffer, context->backing + operation->OffsetBytes, operation->DataLength);
    }
    *outputLength = operation->DataLength;
    context->readCalls.fetch_add(1, std::memory_order_relaxed);
    context->readBytes.fetch_add(operation->DataLength, std::memory_order_relaxed);
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AK_CALL ProbeReadSource(
    void* diskContext,
    const AK_READ_OP* operation,
    const void** outSource,
    UINT32* outDataLength)
{
    auto* context = static_cast<ProbeContext*>(diskContext);
    if (context == nullptr || operation == nullptr || outSource == nullptr || outDataLength == nullptr) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    *outSource = nullptr;
    *outDataLength = 0;
    if (operation->DataLength == 0 || !RangeWithinDisk(operation)) {
        return AK_STATUS_NOT_SUPPORTED;
    }

    std::lock_guard<std::mutex> guard(context->leaseLock);
    if (HasOverlappingLease(context, operation->OffsetBytes, operation->DataLength, true)) {
        context->leaseConflicts.fetch_add(1, std::memory_order_relaxed);
        return AK_STATUS_NOT_SUPPORTED;
    }

    AddLease(context, operation->OffsetBytes, operation->DataLength, false);
    *outSource = context->backing + operation->OffsetBytes;
    *outDataLength = operation->DataLength;
    context->readSourceCalls.fetch_add(1, std::memory_order_relaxed);
    return AK_STATUS_SUCCESS;
}

static VOID AK_CALL ProbeReleaseReadSources(void* diskContext, UINT32 leaseCount)
{
    auto* context = static_cast<ProbeContext*>(diskContext);
    if (context == nullptr || leaseCount == 0) {
        return;
    }

    std::lock_guard<std::mutex> guard(context->leaseLock);
    RemoveLeases(context, leaseCount, false);
    context->readLeaseReleases.fetch_add(leaseCount, std::memory_order_relaxed);
}

static void* AK_CALL ProbeAcquireWriteSlotBuffer(void*, UINT32 capacity)
{
    if (capacity == 0) {
        return nullptr;
    }
    return HeapAlloc(GetProcessHeap(), 0, capacity);
}

static VOID AK_CALL ProbeReleaseWriteSlotBuffer(void*, void* buffer, UINT32)
{
    if (buffer != nullptr) {
        HeapFree(GetProcessHeap(), 0, buffer);
    }
}

static AK_STATUS AK_CALL ProbeStageWrite(
    void* diskContext,
    const AK_WRITE_OP* operation,
    void* slotBuffer,
    UINT32 slotCapacity,
    const void* dataBuffer,
    UINT32 dataLength,
    void** outReplacementBuffer)
{
    auto* context = static_cast<ProbeContext*>(diskContext);
    if (context == nullptr || operation == nullptr || slotBuffer == nullptr ||
        dataBuffer == nullptr || outReplacementBuffer == nullptr) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    *outReplacementBuffer = nullptr;
    if (dataLength != operation->DataLength ||
        slotCapacity < YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + dataLength ||
        !RangeWithinDisk(operation)) {
        context->callbackErrors.fetch_add(1, std::memory_order_relaxed);
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (dataLength != 0) {
        memcpy(context->backing + operation->OffsetBytes, dataBuffer, dataLength);
    }
    context->writeCalls.fetch_add(1, std::memory_order_relaxed);
    context->writeBytes.fetch_add(dataLength, std::memory_order_relaxed);
    *outReplacementBuffer = slotBuffer;
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AK_CALL ProbeWriteTarget(
    void* diskContext,
    const AK_WRITE_OP* operation,
    void** outTarget)
{
    auto* context = static_cast<ProbeContext*>(diskContext);
    if (context == nullptr || operation == nullptr || outTarget == nullptr) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    *outTarget = nullptr;
    if (operation->DataLength == 0 || !RangeWithinDisk(operation)) {
        return AK_STATUS_NOT_SUPPORTED;
    }

    std::lock_guard<std::mutex> guard(context->leaseLock);
    if (HasOverlappingLease(context, operation->OffsetBytes, operation->DataLength, false)) {
        context->leaseConflicts.fetch_add(1, std::memory_order_relaxed);
        return AK_STATUS_NOT_SUPPORTED;
    }

    AddLease(context, operation->OffsetBytes, operation->DataLength, true);
    *outTarget = context->backing + operation->OffsetBytes;
    context->writeTargetCalls.fetch_add(1, std::memory_order_relaxed);
    return AK_STATUS_SUCCESS;
}

static VOID AK_CALL ProbeReleaseWriteTargets(void* diskContext, UINT32 targetCount)
{
    auto* context = static_cast<ProbeContext*>(diskContext);
    if (context == nullptr || targetCount == 0) {
        return;
    }

    std::lock_guard<std::mutex> guard(context->leaseLock);
    RemoveLeases(context, targetCount, true);
    context->writeLeaseReleases.fetch_add(targetCount, std::memory_order_relaxed);
}

/* The probe has no staging to commit: DIRECT writes already landed in the
   backing buffer and stage_write copies into it immediately. The callback is
   required by the slot path, so it only records the terminal state. */
static VOID AK_CALL ProbeWriteEventFinished(
    void* diskContext,
    UINT64 eventId,
    AK_STATUS status)
{
    auto* context = static_cast<ProbeContext*>(diskContext);
    if (context == nullptr) {
        return;
    }

    context->writeFinished.fetch_add(1, std::memory_order_relaxed);
    if (status != AK_STATUS_SUCCESS) {
        context->writeFinishedFailures.fetch_add(1, std::memory_order_relaxed);
        fprintf(
            stderr,
            "[Layer3] write_event_finished event=%llu status=0x%08lX\n",
            static_cast<unsigned long long>(eventId),
            static_cast<unsigned long>(status));
    }
}

/* Wait past KMDF's 3 second StopResponse window without blocking shutdown.
   AppKernel still submits StopResponse after the callback returns; the expired
   approval is rejected with STATUS_INVALID_PARAMETER and reported through
   StopResult, so the disk stays. */
static void DelayStopAck(const ProbeContext* context, UINT32 delayMs)
{
    const ULONGLONG deadline = GetTickCount64() + delayMs;
    while (GetTickCount64() < deadline) {
        if (context->stopEvent != NULL) {
            if (WaitForSingleObject(context->stopEvent, 100) == WAIT_OBJECT_0) {
                break;
            }
        } else {
            Sleep(100);
        }
    }
}

static AK_EVENT_RESULT AK_CALL ProbeDiskEvent(void* diskContext, const AK_DISK_EVENT* eventRecord)
{
    auto* context = static_cast<ProbeContext*>(diskContext);
    if (context == nullptr || eventRecord == nullptr) {
        return AkEventNotHandled;
    }

    if (eventRecord->Type == AkDiskEventStopRequest) {
        const UINT32 attempt = eventRecord->Flags;
        const bool delayed =
            context->ackDelayMs != 0 &&
            InterlockedExchange(&context->firstStopDelayPending, 0) != 0;
        context->stopRequests.fetch_add(1, std::memory_order_relaxed);
        context->lastStopAttempt.store(attempt, std::memory_order_relaxed);

        if (delayed) {
            fprintf(
                stderr,
                "[Layer3] stop_request attempt=%u delayed_ack_ms=%u "
                "expected_driver_timeout_ms=3000\n",
                attempt,
                context->ackDelayMs);
            DelayStopAck(context, context->ackDelayMs);
        }

        /* Returning AkEventHandled makes AppKernel submit StopResponse with
           this attempt; the final SCSI/KMDF decision arrives later through
           StopResult. The probe has no staging to prepare. */
        context->stopHandled.fetch_add(1, std::memory_order_relaxed);
        if (delayed) {
            context->delayedAcks.fetch_add(1, std::memory_order_relaxed);
        }
        fprintf(
            stderr,
            "[Layer3] stop_request attempt=%u result=handled delayed=%u\n",
            attempt,
            delayed ? 1u : 0u);
        return AkEventHandled;
    }

    if (eventRecord->Type == AkDiskEventStopResult) {
        const UINT32 attempt = eventRecord->Flags;
        context->stopResults.fetch_add(1, std::memory_order_relaxed);
        if (context->lastStopAttempt.load(std::memory_order_relaxed) != attempt) {
            context->callbackErrors.fetch_add(1, std::memory_order_relaxed);
        }
        const bool committed = eventRecord->Status == AK_STATUS_SUCCESS;
        if (committed) {
            context->stopCommitted.fetch_add(1, std::memory_order_relaxed);
        } else {
            context->stopFailed.fetch_add(1, std::memory_order_relaxed);
        }
        fprintf(
            stderr,
            "[Layer3] stop_result attempt=%u status=0x%08lX committed=%u\n",
            attempt,
            static_cast<unsigned long>(eventRecord->Status),
            committed ? 1u : 0u);
        return AkEventHandled;
    }

    if (eventRecord->Type == AkDiskEventDeviceRemoved) {
        context->deviceRemoved.fetch_add(1, std::memory_order_relaxed);
        fprintf(
            stderr,
            "[Layer3] DeviceRemoved runtime=%llu\n",
            static_cast<unsigned long long>(eventRecord->DiskRuntimeId));
        return AkEventHandled;
    }

    fprintf(
        stderr,
        "[Layer3] event_unknown type=%d runtime=%llu\n",
        static_cast<int>(eventRecord->Type),
        static_cast<unsigned long long>(eventRecord->DiskRuntimeId));
    return AkEventNotHandled;
}

static AK_DISK_OPS BuildSlotDiskOps()
{
    AK_DISK_OPS ops{};
    ops.read_bytes = ProbeRead;
    ops.acquire_write_slot_buffer = ProbeAcquireWriteSlotBuffer;
    ops.release_write_slot_buffer = ProbeReleaseWriteSlotBuffer;
    ops.stage_write = ProbeStageWrite;
    ops.on_event = ProbeDiskEvent;
    ops.write_event_finished = ProbeWriteEventFinished;
    ops.read_source = ProbeReadSource;
    ops.release_read_sources = ProbeReleaseReadSources;
    ops.write_target = ProbeWriteTarget;
    ops.release_write_targets = ProbeReleaseWriteTargets;
    return ops;
}

static AK_DISK_OPS BuildPageDiskOps()
{
    AK_DISK_OPS ops{};
    ops.on_event = ProbeDiskEvent;
    return ops;
}

static DWORD WINAPI ResponseWorker(void* parameter)
{
    auto* runtime = static_cast<ProbeRuntime*>(parameter);
    while (WaitForSingleObject(runtime->stopEvent, 0) != WAIT_OBJECT_0) {
        AK_RESPONSE response{};
        AK_STATUS status = runtime->waitResponse(runtime->session, 1000, &response);
        if (status == AK_STATUS_TIMEOUT) {
            continue;
        }
        if (status != AK_STATUS_SUCCESS) {
            runtime->responseErrors.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        switch (response.Type) {
        case AkResponseDiskOnline:
            runtime->onlineResponses.fetch_add(1, std::memory_order_relaxed);
            break;
        case AkResponseDiskRemoved:
            runtime->removedResponses.fetch_add(1, std::memory_order_relaxed);
            break;
        default:
            break;
        }
    }
    return 0;
}

static BOOL WINAPI ConsoleHandler(DWORD controlType)
{
    if (gRuntime != nullptr &&
        (controlType == CTRL_C_EVENT || controlType == CTRL_BREAK_EVENT || controlType == CTRL_CLOSE_EVENT)) {
        SetEvent(gRuntime->stopEvent);
        return TRUE;
    }
    return FALSE;
}

static bool LoadApi(
    HMODULE module,
    AkOpenFn* open,
    AkCloseFn* close,
    AkCreateDiskFn* create,
    AkRemoveDiskFn* remove,
    AkQueryDiskStatsFn* query,
    AkWaitResponseFn* waitResponse)
{
    *open = reinterpret_cast<AkOpenFn>(GetProcAddress(module, "AkOpen"));
    *close = reinterpret_cast<AkCloseFn>(GetProcAddress(module, "AkClose"));
    *create = reinterpret_cast<AkCreateDiskFn>(GetProcAddress(module, "AkCreateDisk"));
    *remove = reinterpret_cast<AkRemoveDiskFn>(GetProcAddress(module, "AkRemoveDisk"));
    *query = reinterpret_cast<AkQueryDiskStatsFn>(GetProcAddress(module, "AkQueryDiskStats"));
    *waitResponse = reinterpret_cast<AkWaitResponseFn>(GetProcAddress(module, "AkWaitResponse"));
    return *open != nullptr && *close != nullptr && *create != nullptr && *remove != nullptr &&
        *query != nullptr && *waitResponse != nullptr;
}

static bool InitializeMedia(ProbeRuntime* runtime)
{
    ProbeContext& context = runtime->context;
    if (context.path == ProbePath::Page) {
        HANDLE section = CreateFileMappingW(
            INVALID_HANDLE_VALUE,
            nullptr,
            PAGE_READWRITE,
            static_cast<DWORD>(kDiskBytes >> 32),
            static_cast<DWORD>(kDiskBytes & 0xFFFFFFFFull),
            nullptr);
        if (section == nullptr) {
            return false;
        }
        void* view = MapViewOfFile(
            section,
            FILE_MAP_READ | FILE_MAP_WRITE,
            0,
            0,
            static_cast<SIZE_T>(kDiskBytes));
        if (view == nullptr) {
            CloseHandle(section);
            return false;
        }
        context.mediaSection = section;
        context.backing = static_cast<unsigned char*>(view);
    } else {
        context.backing = static_cast<unsigned char*>(VirtualAlloc(
            nullptr, kDiskBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (context.backing == nullptr) {
            return false;
        }
    }

    for (UINT64 offset = 0; offset < kDiskBytes; offset += 4096) {
        *reinterpret_cast<volatile ULONG*>(context.backing + offset) = 0;
    }
    return true;
}

static void ReleaseMedia(ProbeRuntime* runtime)
{
    ProbeContext& context = runtime->context;
    if (context.backing != nullptr) {
        if (context.path == ProbePath::Page) {
            UnmapViewOfFile(context.backing);
        } else {
            VirtualFree(context.backing, 0, MEM_RELEASE);
        }
        context.backing = nullptr;
    }
    if (context.mediaSection != nullptr) {
        CloseHandle(context.mediaSection);
        context.mediaSection = nullptr;
    }
}

static void ProbeLeaseCounts(ProbeContext* context, UINT64* readLeases, UINT64* writeLeases)
{
    std::lock_guard<std::mutex> guard(context->leaseLock);
    UINT64 reads = 0;
    UINT64 writes = 0;
    for (const LeaseRange& lease : context->leases) {
        if (lease.IsWrite) {
            writes++;
        } else {
            reads++;
        }
    }
    *readLeases = reads;
    *writeLeases = writes;
}

static void PrintUsage()
{
    fwprintf(
        stderr,
        L"usage: Layer3AppKernelProbe.exe [slot|page|path=slot|path=page] "
        L"[duration-seconds] [ack-delay-ms]\n"
        L"  default path=slot, duration=900, ack-delay=0\n");
}

int wmain(int argc, wchar_t** argv)
{
    const wchar_t* pathText = L"slot";
    int argIndex = 1;
    if (argc > 1) {
        if (wcscmp(argv[1], L"slot") == 0 || wcscmp(argv[1], L"page") == 0) {
            pathText = argv[1];
            argIndex = 2;
        } else if (wcsncmp(argv[1], L"path=", 5) == 0) {
            pathText = argv[1] + 5;
            argIndex = 2;
        }
    }

    ProbePath path = ProbePath::Slot;
    if (wcscmp(pathText, L"slot") == 0) {
        path = ProbePath::Slot;
    } else if (wcscmp(pathText, L"page") == 0) {
        path = ProbePath::Page;
    } else {
        PrintUsage();
        return 1;
    }

    unsigned int durationSeconds = 900;
    unsigned int ackDelayMs = 0;
    if (argc > argIndex) {
        durationSeconds = _wtoi(argv[argIndex]);
        if (durationSeconds == 0) {
            PrintUsage();
            return 1;
        }
    }
    if (argc > argIndex + 1) {
        ackDelayMs = _wtoi(argv[argIndex + 1]);
        if (ackDelayMs > 60000) {
            PrintUsage();
            return 1;
        }
    }

    HMODULE appKernel = LoadLibraryW(L"AppKernel.dll");
    if (appKernel == nullptr) {
        appKernel = LoadLibraryW(L"libAppKernel.dll");
    }
    if (appKernel == nullptr) {
        fwprintf(stderr, L"LoadLibrary AppKernel.dll failed: %lu\n", GetLastError());
        return 2;
    }

    AkOpenFn akOpen = nullptr;
    AkCloseFn akClose = nullptr;
    AkCreateDiskFn akCreateDisk = nullptr;
    AkRemoveDiskFn akRemoveDisk = nullptr;
    AkQueryDiskStatsFn akQueryDiskStats = nullptr;
    AkWaitResponseFn akWaitResponse = nullptr;
    if (!LoadApi(
            appKernel,
            &akOpen,
            &akClose,
            &akCreateDisk,
            &akRemoveDisk,
            &akQueryDiskStats,
            &akWaitResponse)) {
        fwprintf(stderr, L"AppKernel exports are incomplete: %lu\n", GetLastError());
        FreeLibrary(appKernel);
        return 3;
    }

    ProbeRuntime runtime;
    runtime.context.path = path;
    runtime.stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (runtime.stopEvent == nullptr) {
        fwprintf(stderr, L"create stop event failed: %lu\n", GetLastError());
        FreeLibrary(appKernel);
        return 4;
    }
    if (!InitializeMedia(&runtime)) {
        fwprintf(stderr, L"allocate 1 GiB media failed: %lu\n", GetLastError());
        CloseHandle(runtime.stopEvent);
        FreeLibrary(appKernel);
        return 4;
    }
    runtime.context.stopEvent = runtime.stopEvent;
    runtime.context.ackDelayMs = ackDelayMs;

    AK_OPEN_PARAMS openParams{};
    openParams.InitialResponseQueueCapacity = 4096;
    openParams.InitialSessionNoticeQueueCapacity = 64;
    openParams.LogFn = ProbeLog;
    openParams.LogCtx = nullptr;
    AK_STATUS status = akOpen(&openParams, &runtime.session);
    if (status != AK_STATUS_SUCCESS) {
        fwprintf(stderr, L"AkOpen failed: 0x%08lX\n", static_cast<unsigned long>(status));
        ReleaseMedia(&runtime);
        CloseHandle(runtime.stopEvent);
        FreeLibrary(appKernel);
        return 5;
    }

    AK_DISK_PARAMS diskParams{};
    diskParams.ClientToken = 1;
    diskParams.SectorSize = kSectorSize;
    diskParams.DiskSizeBytes = kDiskBytes;
    diskParams.QueueDepth = kQueueDepth;
    diskParams.WriteSlotBytes = kWriteSlotBytes;
    diskParams.ReadWorkerCount = path == ProbePath::Slot ? kReadWorkers : 0;
    diskParams.WriteWorkerCount = path == ProbePath::Slot ? kWriteWorkers : 0;
    diskParams.AckBatchMaxRanges = kAckBatchRanges;
    diskParams.ReadOnly = 0;
    diskParams.PageDelivery = path == ProbePath::Page ? 1u : 0u;
    diskParams.MediaSection = path == ProbePath::Page
        ? static_cast<UINT64>(reinterpret_cast<ULONG_PTR>(runtime.context.mediaSection))
        : 0;
    wcscpy_s(
        diskParams.FriendlyName,
        path == ProbePath::Page ? L"Layer3 PageProbe" : L"Layer3 SlotProbe");

    const AK_DISK_OPS diskOps =
        path == ProbePath::Slot ? BuildSlotDiskOps() : BuildPageDiskOps();
    status = akCreateDisk(
        runtime.session,
        &diskParams,
        &diskOps,
        &runtime.context,
        &runtime.disk);
    if (status != AK_STATUS_SUCCESS) {
        fwprintf(stderr, L"AkCreateDisk failed: 0x%08lX\n", static_cast<unsigned long>(status));
        akClose(runtime.session);
        ReleaseMedia(&runtime);
        CloseHandle(runtime.stopEvent);
        FreeLibrary(appKernel);
        return 6;
    }

    runtime.waitResponse = akWaitResponse;
    runtime.responseThread = CreateThread(nullptr, 0, ResponseWorker, &runtime, 0, nullptr);
    if (runtime.responseThread == nullptr) {
        fwprintf(stderr, L"response thread failed: %lu\n", GetLastError());
        akRemoveDisk(runtime.disk);
        akClose(runtime.session);
        ReleaseMedia(&runtime);
        CloseHandle(runtime.stopEvent);
        FreeLibrary(appKernel);
        return 7;
    }

    gRuntime = &runtime;
    SetConsoleCtrlHandler(ConsoleHandler, TRUE);
    wprintf(
        L"ready path=%ls disk=%lu size=1 GiB media=%ls queue_depth=%lu "
        L"read_workers=%u write_workers=%u duration=%u seconds ack_delay_ms=%u\n",
        PathName(path),
        static_cast<unsigned long>(runtime.disk),
        path == ProbePath::Page ? L"pagefile-backed section" : L"regular user memory",
        kQueueDepth,
        path == ProbePath::Slot ? kReadWorkers : 0,
        path == ProbePath::Slot ? kWriteWorkers : 0,
        durationSeconds,
        ackDelayMs);
    fflush(stdout);
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(durationSeconds) * 1000;
    while (WaitForSingleObject(runtime.stopEvent, 1000) == WAIT_TIMEOUT && GetTickCount64() < deadline) {
    }

    SetEvent(runtime.stopEvent);
    WaitForSingleObject(runtime.responseThread, 10000);
    if (runtime.context.deviceRemoved.load(std::memory_order_relaxed) == 0) {
        AK_DISK_STATS stats{};
        if (akQueryDiskStats(runtime.disk, &stats) == AK_STATUS_SUCCESS) {
            wprintf(
                L"appkernel read_posts=%llu read_completions=%llu read_acks=%llu "
                L"write_posts=%llu write_completions=%llu ack_flushes=%llu "
                L"ack_ranges=%llu ack_range_failures=%llu\n",
                static_cast<unsigned long long>(stats.ReadSlotPosts),
                static_cast<unsigned long long>(stats.ReadSlotCompletions),
                static_cast<unsigned long long>(stats.ReadAckCommands),
                static_cast<unsigned long long>(stats.WriteSlotPosts),
                static_cast<unsigned long long>(stats.WriteSlotCompletions),
                static_cast<unsigned long long>(stats.WriteAckFlushes),
                static_cast<unsigned long long>(stats.WriteAckRanges),
                static_cast<unsigned long long>(stats.WriteAckRangeFailures));
        }
    }
    UINT64 readLeases = 0;
    UINT64 writeLeases = 0;
    ProbeLeaseCounts(&runtime.context, &readLeases, &writeLeases);
    wprintf(
        L"callbacks read_calls=%llu read_bytes=%llu write_calls=%llu write_bytes=%llu "
        L"write_finished=%llu write_finished_failures=%llu callback_errors=%llu "
        L"online=%llu removed=%llu response_errors=%llu\n",
        static_cast<unsigned long long>(runtime.context.readCalls.load()),
        static_cast<unsigned long long>(runtime.context.readBytes.load()),
        static_cast<unsigned long long>(runtime.context.writeCalls.load()),
        static_cast<unsigned long long>(runtime.context.writeBytes.load()),
        static_cast<unsigned long long>(runtime.context.writeFinished.load()),
        static_cast<unsigned long long>(runtime.context.writeFinishedFailures.load()),
        static_cast<unsigned long long>(runtime.context.callbackErrors.load()),
        static_cast<unsigned long long>(runtime.onlineResponses.load()),
        static_cast<unsigned long long>(runtime.removedResponses.load()),
        static_cast<unsigned long long>(runtime.responseErrors.load()));
    wprintf(
        L"direct read_sources=%llu write_targets=%llu lease_conflicts=%llu "
        L"read_releases=%llu write_releases=%llu read_leases_held=%llu "
        L"write_leases_held=%llu\n",
        static_cast<unsigned long long>(runtime.context.readSourceCalls.load()),
        static_cast<unsigned long long>(runtime.context.writeTargetCalls.load()),
        static_cast<unsigned long long>(runtime.context.leaseConflicts.load()),
        static_cast<unsigned long long>(runtime.context.readLeaseReleases.load()),
        static_cast<unsigned long long>(runtime.context.writeLeaseReleases.load()),
        static_cast<unsigned long long>(readLeases),
        static_cast<unsigned long long>(writeLeases));
    wprintf(
        L"events stop_requests=%llu stop_handled=%llu stop_results=%llu "
        L"stop_committed=%llu stop_failed=%llu delayed_acks=%llu "
        L"device_removed=%llu\n",
        static_cast<unsigned long long>(runtime.context.stopRequests.load()),
        static_cast<unsigned long long>(runtime.context.stopHandled.load()),
        static_cast<unsigned long long>(runtime.context.stopResults.load()),
        static_cast<unsigned long long>(runtime.context.stopCommitted.load()),
        static_cast<unsigned long long>(runtime.context.stopFailed.load()),
        static_cast<unsigned long long>(runtime.context.delayedAcks.load()),
        static_cast<unsigned long long>(runtime.context.deviceRemoved.load()));

    SetConsoleCtrlHandler(ConsoleHandler, FALSE);
    gRuntime = nullptr;
    CloseHandle(runtime.responseThread);
    if (runtime.context.deviceRemoved.load(std::memory_order_relaxed) == 0) {
        akRemoveDisk(runtime.disk);
    }
    akClose(runtime.session);
    ReleaseMedia(&runtime);
    CloseHandle(runtime.stopEvent);
    FreeLibrary(appKernel);
    return 0;
}
