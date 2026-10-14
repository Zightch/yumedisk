#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>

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

struct ProbeContext {
    unsigned char* backing = nullptr;
    UINT64 readCalls = 0;
    UINT64 writeCalls = 0;
    UINT64 readBytes = 0;
    UINT64 writeBytes = 0;
    UINT64 callbackErrors = 0;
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
    if (operation->OffsetBytes > kDiskBytes || operation->DataLength > kDiskBytes - operation->OffsetBytes) {
        context->callbackErrors++;
        *outputLength = 0;
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (operation->DataLength != 0) {
        memcpy(outputBuffer, context->backing + operation->OffsetBytes, operation->DataLength);
    }
    *outputLength = operation->DataLength;
    context->readCalls++;
    context->readBytes += operation->DataLength;
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AK_CALL ProbeStageWrite(
    void* diskContext,
    const AK_WRITE_OP* operation,
    const void* dataBuffer,
    UINT32 dataLength)
{
    auto* context = static_cast<ProbeContext*>(diskContext);
    if (context == nullptr || operation == nullptr || dataBuffer == nullptr) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (dataLength != operation->DataLength ||
        operation->OffsetBytes > kDiskBytes ||
        dataLength > kDiskBytes - operation->OffsetBytes) {
        context->callbackErrors++;
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (dataLength != 0) {
        memcpy(context->backing + operation->OffsetBytes, dataBuffer, dataLength);
    }
    context->writeCalls++;
    context->writeBytes += dataLength;
    return AK_STATUS_SUCCESS;
}

static void AK_CALL ProbeDiskEvent(void*, const AK_DISK_EVENT*)
{
}

static const AK_DISK_OPS kDiskOps = {
    ProbeRead,
    ProbeStageWrite,
    ProbeDiskEvent
};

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
                    AkWaitResponseFn* waitResponse)
{
    *open = reinterpret_cast<AkOpenFn>(GetProcAddress(module, "AkOpen"));
    *close = reinterpret_cast<AkCloseFn>(GetProcAddress(module, "AkClose"));
    *create = reinterpret_cast<AkCreateDiskFn>(GetProcAddress(module, "AkCreateDisk"));
    *remove = reinterpret_cast<AkRemoveDiskFn>(GetProcAddress(module, "AkRemoveDisk"));
    *query = reinterpret_cast<AkQueryDiskStatsFn>(GetProcAddress(module, "AkQueryDiskStats"));
    *waitResponse = reinterpret_cast<AkWaitResponseFn>(GetProcAddress(module, "AkWaitResponse"));
    return *open != nullptr && *close != nullptr && *create != nullptr && *remove != nullptr && *query != nullptr && *waitResponse != nullptr;
}

int wmain(int argc, wchar_t** argv)
{
    unsigned int durationSeconds = 900;
    if (argc > 1) {
        durationSeconds = _wtoi(argv[1]);
        if (durationSeconds == 0) {
            fwprintf(stderr, L"usage: Layer3AppKernelProbe.exe [duration-seconds]\n");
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
    if (!LoadApi(appKernel, &akOpen, &akClose, &akCreateDisk, &akRemoveDisk, &akQueryDiskStats, &akWaitResponse)) {
        fwprintf(stderr, L"AppKernel exports are incomplete: %lu\n", GetLastError());
        FreeLibrary(appKernel);
        return 3;
    }
    fprintf(stderr, "exports open=%p close=%p create=%p wait=%p\n", (void*)akOpen, (void*)akClose, (void*)akCreateDisk, (void*)akWaitResponse);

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
    wprintf(L"ready target=0 size=1 GiB regular user memory queue_depth=%lu read_workers=%u write_workers=%u duration=%u seconds\n",
            kQueueDepth, kReadWorkers, kWriteWorkers, durationSeconds);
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
    wprintf(L"callbacks read_calls=%llu read_bytes=%llu write_calls=%llu write_bytes=%llu callback_errors=%llu online=%llu committed=%llu rejected=%llu response_errors=%llu\n",
            static_cast<unsigned long long>(runtime.context.readCalls),
            static_cast<unsigned long long>(runtime.context.readBytes),
            static_cast<unsigned long long>(runtime.context.writeCalls),
            static_cast<unsigned long long>(runtime.context.writeBytes),
            static_cast<unsigned long long>(runtime.context.callbackErrors),
            static_cast<unsigned long long>(runtime.onlineResponses.load()),
            static_cast<unsigned long long>(runtime.writeCommitted.load()),
            static_cast<unsigned long long>(runtime.writeRejected.load()),
            static_cast<unsigned long long>(runtime.responseErrors.load()));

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
