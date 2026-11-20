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

static const UINT32 kTargetId = 0;
static const UINT32 kSectorSize = 512;
static const UINT64 kDiskBytes = 1ull << 30;
static const UINT32 kReadSplitBytes = 1u << 20;
static const UINT32 kWriteSlotBytes = 1u << 20;
static const UINT32 kQueueDepth = 128;
static const UINT16 kReadWorkers = 8;
static const UINT16 kWriteWorkers = 8;
static const UINT32 kAckBatchRanges = 64;

struct LeaseRange {
    UINT64 Offset;
    UINT32 Length;
    bool IsWrite;
};

using AkReportStagingAdoptedFn = AK_STATUS (AK_CALL*)(AK_DISK*, INT32, UINT32, UINT32, UINT32);

struct ProbeContext {
    unsigned char* backing = nullptr;
    AK_DISK* disk = nullptr;
    AkReportStagingAdoptedFn reportStagingAdopted = nullptr;
    HANDLE stopEvent = NULL;
    /* Optional one-shot delay for the first StopPending ack. Zero keeps the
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
    std::atomic<UINT64> stopPendingEvents{0};
    std::atomic<UINT64> adoptAcks{0};
    std::atomic<UINT64> delayedAcks{0};
    std::atomic<UINT64> adoptAckFailures{0};
    std::atomic<UINT64> callbackErrors{0};
};

struct ProbeRuntime {
    ProbeContext context;
    AK_SESSION* session = nullptr;
    AK_DISK* disk = nullptr;
    HANDLE stopEvent = NULL;
    HANDLE responseThread = NULL;
    AK_STATUS (AK_CALL* waitResponse)(AK_SESSION*, DWORD, AK_RESPONSE*) = nullptr;
    std::atomic<UINT64> onlineResponses{0};
    std::atomic<UINT64> writeCommitted{0};
    std::atomic<UINT64> writeRejected{0};
    std::atomic<UINT64> responseErrors{0};
};

using AkOpenFn = AK_STATUS (AK_CALL*)(const AK_OPEN_PARAMS*, AK_SESSION**);
using AkCloseFn = VOID (AK_CALL*)(AK_SESSION*);
using AkCreateDiskFn = AK_STATUS (AK_CALL*)(AK_SESSION*, const AK_DISK_PARAMS*, const AK_DISK_OPS*, void*, AK_DISK**);
using AkRemoveDiskFn = AK_STATUS (AK_CALL*)(AK_DISK*);
using AkQueryDiskStatsFn = AK_STATUS (AK_CALL*)(AK_DISK*, AK_DISK_STATS*);
using AkWaitResponseFn = AK_STATUS (AK_CALL*)(AK_SESSION*, DWORD, AK_RESPONSE*);

static ProbeRuntime* gRuntime = nullptr;

static void AK_CALL ProbeLog(void*, INT level, const char* text)
{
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

/* Wait past the driver's 3 second adopt window without blocking shutdown.
   AppKernel delivers the event on its worker, so this also delays the next
   event until the late ack has been sent; that is the intended one-shot test. */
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

static void AK_CALL ProbeDiskEvent(void* diskContext, const AK_DISK_EVENT* eventRecord)
{
    auto* context = static_cast<ProbeContext*>(diskContext);
    if (context == nullptr || eventRecord == nullptr) {
        return;
    }

    if (eventRecord->Type == AkDiskEventStopPending) {
        const UINT32 attempt = eventRecord->Flags;
        const bool delayed =
            context->ackDelayMs != 0 &&
            InterlockedExchange(&context->firstStopDelayPending, 0) != 0;
        context->stopPendingEvents.fetch_add(1, std::memory_order_relaxed);
        if (context->disk == nullptr || context->reportStagingAdopted == nullptr) {
            context->adoptAckFailures.fetch_add(1, std::memory_order_relaxed);
            fprintf(
                stderr,
                "[Layer3] stop_pending_events target=%u attempt=%u ack=no-disk\n",
                eventRecord->TargetId,
                attempt);
            return;
        }

        if (delayed) {
            fprintf(
                stderr,
                "[Layer3] stop_pending_events target=%u attempt=%u "
                "delayed_ack_ms=%u expected_driver_timeout_ms=3000\n",
                eventRecord->TargetId,
                attempt,
                context->ackDelayMs);
            DelayStopAck(context, context->ackDelayMs);
        }

        /* The probe keeps no staging, so the only correct answer to the driver's
           StopPending is AkReportStagingAdopted(disk, 0, 0, 0, attempt): the
           attempt comes from the event Flags and the driver sends
           YumeDiskCommandAdoptStagingAck and completes the eject SRB. */
        AK_STATUS status = context->reportStagingAdopted(
            context->disk,
            0,
            0,
            0,
            attempt);
        if (status == AK_STATUS_SUCCESS) {
            context->adoptAcks.fetch_add(1, std::memory_order_relaxed);
            if (delayed) {
                context->delayedAcks.fetch_add(1, std::memory_order_relaxed);
            }
            fprintf(
                stderr,
                "[Layer3] stop_pending_events target=%u attempt=%u ack=success delayed=%u\n",
                eventRecord->TargetId,
                attempt,
                delayed ? 1u : 0u);
        } else {
            context->adoptAckFailures.fetch_add(1, std::memory_order_relaxed);
            fprintf(
                stderr,
                "[Layer3] stop_pending_events target=%u attempt=%u ack=0x%08lX delayed=%u\n",
                eventRecord->TargetId,
                attempt,
                static_cast<unsigned long>(status),
                delayed ? 1u : 0u);
        }
        return;
    }

    if (eventRecord->Type == AkDiskEventTargetRemoved) {
        fprintf(stderr, "[Layer3] TargetRemoved target=%u\n", eventRecord->TargetId);
    }
}

static AK_DISK_OPS BuildDiskOps()
{
    AK_DISK_OPS ops{};
    ops.read_bytes = ProbeRead;
    ops.acquire_write_slot_buffer = ProbeAcquireWriteSlotBuffer;
    ops.release_write_slot_buffer = ProbeReleaseWriteSlotBuffer;
    ops.stage_write = ProbeStageWrite;
    ops.on_event = ProbeDiskEvent;
    ops.read_source = ProbeReadSource;
    ops.release_read_sources = ProbeReleaseReadSources;
    ops.write_target = ProbeWriteTarget;
    ops.release_write_targets = ProbeReleaseWriteTargets;
    return ops;
}

static AK_DISK_OPS kDiskOps = BuildDiskOps();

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
        case AkResponseWriteFinalCommitted:
            runtime->writeCommitted.fetch_add(1, std::memory_order_relaxed);
            break;
        case AkResponseWriteFinalRejected:
            runtime->writeRejected.fetch_add(1, std::memory_order_relaxed);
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

static bool LoadApi(HMODULE module,
                    AkOpenFn* open,
                    AkCloseFn* close,
                    AkCreateDiskFn* create,
                    AkRemoveDiskFn* remove,
                    AkQueryDiskStatsFn* query,
                    AkWaitResponseFn* waitResponse,
                    AkReportStagingAdoptedFn* reportStagingAdopted)
{
    *open = reinterpret_cast<AkOpenFn>(GetProcAddress(module, "AkOpen"));
    *close = reinterpret_cast<AkCloseFn>(GetProcAddress(module, "AkClose"));
    *create = reinterpret_cast<AkCreateDiskFn>(GetProcAddress(module, "AkCreateDisk"));
    *remove = reinterpret_cast<AkRemoveDiskFn>(GetProcAddress(module, "AkRemoveDisk"));
    *query = reinterpret_cast<AkQueryDiskStatsFn>(GetProcAddress(module, "AkQueryDiskStats"));
    *waitResponse = reinterpret_cast<AkWaitResponseFn>(GetProcAddress(module, "AkWaitResponse"));
    *reportStagingAdopted = reinterpret_cast<AkReportStagingAdoptedFn>(
        GetProcAddress(module, "AkReportStagingAdopted"));
    return *open != nullptr && *close != nullptr && *create != nullptr && *remove != nullptr &&
        *query != nullptr && *waitResponse != nullptr && *reportStagingAdopted != nullptr;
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

int wmain(int argc, wchar_t** argv)
{
    unsigned int durationSeconds = 900;
    unsigned int ackDelayMs = 0;
    if (argc > 1) {
        durationSeconds = _wtoi(argv[1]);
        if (durationSeconds == 0) {
            fwprintf(
                stderr,
                L"usage: Layer3AppKernelProbe.exe [duration-seconds] [ack-delay-ms]\n");
            return 1;
        }
    }
    if (argc > 2) {
        ackDelayMs = _wtoi(argv[2]);
        if (ackDelayMs > 60000) {
            fwprintf(
                stderr,
                L"usage: Layer3AppKernelProbe.exe [duration-seconds] [ack-delay-ms]\n");
            return 1;
        }
    }

    HMODULE appKernel = LoadLibraryW(L"libAppKernel.dll");
    fprintf(stderr, "after LoadLibrary module=%p error=%lu\n", appKernel, GetLastError());
    if (appKernel == nullptr) {
        fwprintf(stderr, L"LoadLibrary libAppKernel.dll failed: %lu\n", GetLastError());
        return 2;
    }

    AkOpenFn akOpen = nullptr;
    AkCloseFn akClose = nullptr;
    AkCreateDiskFn akCreateDisk = nullptr;
    AkRemoveDiskFn akRemoveDisk = nullptr;
    AkQueryDiskStatsFn akQueryDiskStats = nullptr;
    AkWaitResponseFn akWaitResponse = nullptr;
    AkReportStagingAdoptedFn akReportStagingAdopted = nullptr;
    if (!LoadApi(
            appKernel,
            &akOpen,
            &akClose,
            &akCreateDisk,
            &akRemoveDisk,
            &akQueryDiskStats,
            &akWaitResponse,
            &akReportStagingAdopted)) {
        fwprintf(stderr, L"AppKernel exports are incomplete: %lu\n", GetLastError());
        FreeLibrary(appKernel);
        return 3;
    }
    fprintf(stderr, "exports open=%p close=%p create=%p wait=%p adopt=%p\n",
            (void*)akOpen, (void*)akClose, (void*)akCreateDisk, (void*)akWaitResponse,
            (void*)akReportStagingAdopted);

    ProbeRuntime runtime;
    runtime.stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    runtime.context.backing = static_cast<unsigned char*>(VirtualAlloc(
        nullptr, kDiskBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (runtime.stopEvent == nullptr || runtime.context.backing == nullptr) {
        fwprintf(stderr, L"allocate runtime failed: %lu\n", GetLastError());
        if (runtime.context.backing != nullptr) VirtualFree(runtime.context.backing, 0, MEM_RELEASE);
        if (runtime.stopEvent != nullptr) CloseHandle(runtime.stopEvent);
        FreeLibrary(appKernel);
        return 4;
    }
    for (UINT64 offset = 0; offset < kDiskBytes; offset += 4096) {
        *reinterpret_cast<volatile ULONG*>(runtime.context.backing + offset) = 0;
    }
    runtime.context.stopEvent = runtime.stopEvent;
    runtime.context.ackDelayMs = ackDelayMs;

    AK_OPEN_PARAMS openParams{};
    openParams.HeartbeatIntervalMs = 2000;
    openParams.InitialResponseQueueCapacity = 4096;
    openParams.InitialSessionNoticeQueueCapacity = 64;
    openParams.LogFn = ProbeLog;
    AK_STATUS status = akOpen(&openParams, &runtime.session);
    fprintf(stderr, "after AkOpen status=0x%08lX session=%p\n", static_cast<unsigned long>(status), (void*)runtime.session);
    if (status != AK_STATUS_SUCCESS) {
        fwprintf(stderr, L"AkOpen failed: 0x%08lX\n", static_cast<unsigned long>(status));
        VirtualFree(runtime.context.backing, 0, MEM_RELEASE);
        CloseHandle(runtime.stopEvent);
        FreeLibrary(appKernel);
        return 5;
    }

    AK_DISK_PARAMS diskParams{};
    diskParams.TargetId = kTargetId;
    diskParams.SectorSize = kSectorSize;
    diskParams.DiskSizeBytes = kDiskBytes;
    diskParams.QueueDepth = kQueueDepth;
    diskParams.WriteSlotBytes = kWriteSlotBytes;
    diskParams.ReadSplitBytes = kReadSplitBytes;
    diskParams.ReadWorkerCount = kReadWorkers;
    diskParams.WriteWorkerCount = kWriteWorkers;
    diskParams.AckBatchMaxRanges = kAckBatchRanges;
    wcscpy_s(diskParams.FriendlyName, L"Layer3 AppKernel Probe");

    status = akCreateDisk(runtime.session, &diskParams, &kDiskOps, &runtime.context, &runtime.disk);
    if (status != AK_STATUS_SUCCESS) {
        fwprintf(stderr, L"AkCreateDisk failed: 0x%08lX\n", static_cast<unsigned long>(status));
        akClose(runtime.session);
        VirtualFree(runtime.context.backing, 0, MEM_RELEASE);
        CloseHandle(runtime.stopEvent);
        FreeLibrary(appKernel);
        return 6;
    }

    runtime.context.disk = runtime.disk;
    runtime.context.reportStagingAdopted = akReportStagingAdopted;

    runtime.waitResponse = akWaitResponse;
    runtime.responseThread = CreateThread(nullptr, 0, ResponseWorker, &runtime, 0, nullptr);
    if (runtime.responseThread == nullptr) {
        fwprintf(stderr, L"response thread failed: %lu\n", GetLastError());
        akRemoveDisk(runtime.disk);
        akClose(runtime.session);
        VirtualFree(runtime.context.backing, 0, MEM_RELEASE);
        CloseHandle(runtime.stopEvent);
        FreeLibrary(appKernel);
        return 7;
    }

    gRuntime = &runtime;
    SetConsoleCtrlHandler(ConsoleHandler, TRUE);
    wprintf(L"ready target=0 size=1 GiB regular user memory queue_depth=%lu read_workers=%u write_workers=%u duration=%u seconds ack_delay_ms=%u\n",
            kQueueDepth, kReadWorkers, kWriteWorkers, durationSeconds, ackDelayMs);
    fflush(stdout);
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(durationSeconds) * 1000;
    while (WaitForSingleObject(runtime.stopEvent, 1000) == WAIT_TIMEOUT && GetTickCount64() < deadline) {
    }

    SetEvent(runtime.stopEvent);
    WaitForSingleObject(runtime.responseThread, 10000);
    AK_DISK_STATS stats{};
    if (akQueryDiskStats(runtime.disk, &stats) == AK_STATUS_SUCCESS) {
        wprintf(L"appkernel read_posts=%llu read_completions=%llu read_acks=%llu write_posts=%llu write_completions=%llu ack_flushes=%llu ack_ranges=%llu committed=%llu rejected=%llu\n",
                static_cast<unsigned long long>(stats.ReadSlotPosts),
                static_cast<unsigned long long>(stats.ReadSlotCompletions),
                static_cast<unsigned long long>(stats.ReadAckCommands),
                static_cast<unsigned long long>(stats.WriteSlotPosts),
                static_cast<unsigned long long>(stats.WriteSlotCompletions),
                static_cast<unsigned long long>(stats.WriteAckFlushes),
                static_cast<unsigned long long>(stats.WriteAckRanges),
                static_cast<unsigned long long>(stats.FinalWriteCommitted),
                static_cast<unsigned long long>(stats.FinalWriteRejected));
    }
    UINT64 readLeases = 0;
    UINT64 writeLeases = 0;
    ProbeLeaseCounts(&runtime.context, &readLeases, &writeLeases);
    wprintf(L"callbacks read_calls=%llu read_bytes=%llu write_calls=%llu write_bytes=%llu callback_errors=%llu online=%llu committed=%llu rejected=%llu response_errors=%llu\n",
            static_cast<unsigned long long>(runtime.context.readCalls.load()),
            static_cast<unsigned long long>(runtime.context.readBytes.load()),
            static_cast<unsigned long long>(runtime.context.writeCalls.load()),
            static_cast<unsigned long long>(runtime.context.writeBytes.load()),
            static_cast<unsigned long long>(runtime.context.callbackErrors.load()),
            static_cast<unsigned long long>(runtime.onlineResponses.load()),
            static_cast<unsigned long long>(runtime.writeCommitted.load()),
            static_cast<unsigned long long>(runtime.writeRejected.load()),
            static_cast<unsigned long long>(runtime.responseErrors.load()));
    wprintf(L"direct read_sources=%llu write_targets=%llu lease_conflicts=%llu read_releases=%llu write_releases=%llu read_leases_held=%llu write_leases_held=%llu\n",
            static_cast<unsigned long long>(runtime.context.readSourceCalls.load()),
            static_cast<unsigned long long>(runtime.context.writeTargetCalls.load()),
            static_cast<unsigned long long>(runtime.context.leaseConflicts.load()),
            static_cast<unsigned long long>(runtime.context.readLeaseReleases.load()),
            static_cast<unsigned long long>(runtime.context.writeLeaseReleases.load()),
            static_cast<unsigned long long>(readLeases),
            static_cast<unsigned long long>(writeLeases));
    wprintf(L"stop_pending_events=%llu acks=%llu failures=%llu delayed_acks=%llu\n",
            static_cast<unsigned long long>(runtime.context.stopPendingEvents.load()),
            static_cast<unsigned long long>(runtime.context.adoptAcks.load()),
            static_cast<unsigned long long>(runtime.context.adoptAckFailures.load()),
            static_cast<unsigned long long>(runtime.context.delayedAcks.load()));

    SetConsoleCtrlHandler(ConsoleHandler, FALSE);
    gRuntime = nullptr;
    CloseHandle(runtime.responseThread);
    akRemoveDisk(runtime.disk);
    akClose(runtime.session);
    VirtualFree(runtime.context.backing, 0, MEM_RELEASE);
    CloseHandle(runtime.stopEvent);
    FreeLibrary(appKernel);
    return 0;
}
