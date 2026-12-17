#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdint.h>
#include <stddef.h>
#include <atomic>
#include <memory>
#include <vector>

#include "../../shared/yumedisk_proto.h"

/* The probe stands in for AppKernel on the wire, so it assigns the opaque
   32-bit disk id itself. The driver only uses it as a routing key. */
static const ULONG kDiskHandle = 1;
static const ULONG kSectorSize = 512;
static const SIZE_T kBackingSize = 1ull << 30;
static const ULONG kMaximumTransfer = 1u << 20;
static const ULONG kBatchSlots = 8;
static const ULONG kReadWorkers = 4;
static const ULONG kWriteWorkers = 4;
static const ULONG kWorkerCount = 8;
static const ULONG kWriteSlotCapacity =
    YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + kMaximumTransfer;
static const DWORD kHeartbeatIntervalMs = 2000;
static const DWORD kDefaultAckDelayMs = 4000;
static const ULONG kDefaultCycleIntervalSeconds = 20;
static const DWORD kOperationIdleTimeoutMs = 5000;
static const LONG kStatusInvalidParameter = (LONG)0xC000000DL;
static const LONG kStatusDeviceNotReady = (LONG)0xC00000A3L;
static const DWORD kNotReadyRetryDelayMs = 100;
static const UINT32 kMaxNotReadyRetries = 50;

enum class ProbePath {
    Slot,
    Page
};

enum class OperationState {
    ReadBatch,
    WriteBatch,
    EventSlot
};

struct Runtime;

struct Operation {
    OVERLAPPED Overlapped{};
    Runtime* Owner = nullptr;
    OperationState State = OperationState::ReadBatch;
    ULONG GroupId = 0;
    UINT32 PostedSlotCount = 0;
    UINT32 PostedAckCount = 0;
    /* Bounded retry for the window between CreateDisk returning success and
       the SCSI unit reaching Ready. */
    UINT32 NotReadyRetries = 0;
    /* Posted is true while the driver owns the IOCTL; Busy is true while a
       completion worker is processing the result and may re-post. The cycle
       path waits for both to fall before it removes the disk. */
    std::atomic<bool> Posted{false};
    std::atomic<bool> Busy{false};
    std::vector<unsigned char> Request;
    std::vector<unsigned char> Output;
    std::vector<YUMEDISK_READ_BATCH_ACK> ReadPending;
    std::vector<YUMEDISK_WRITE_ACK_RANGE> WritePending;
};

struct Runtime {
    ProbePath Path = ProbePath::Slot;
    HANDLE Control = INVALID_HANDLE_VALUE;
    HANDLE CompletionPort = NULL;
    HANDLE StopEvent = NULL;
    UINT64 SessionId = 0;
    unsigned char* Backing = nullptr;
    /* Page path only: the pagefile-backed section handed to CreateDisk. */
    HANDLE MediaSection = NULL;
    std::atomic<UINT64> NextTxId{1};
    std::atomic<UINT64> ReadEvents{0};
    std::atomic<UINT64> ReadBytes{0};
    std::atomic<UINT64> WriteSlots{0};
    std::atomic<UINT64> WriteBytes{0};
    std::atomic<UINT64> StopAcks{0};
    std::atomic<UINT64> DelayedAcks{0};
    std::atomic<UINT64> Cycles{0};
    std::atomic<UINT64> Events{0};
    std::atomic<UINT64> NotReadyRetries{0};
    std::atomic<UINT64> Errors{0};
    std::atomic<bool> Paused{false};
    std::atomic<bool> FirstStopDelayPending{true};
    DWORD AckDelayMs = kDefaultAckDelayMs;
    std::vector<std::unique_ptr<Operation>> Operations;
    std::vector<HANDLE> Workers;
};

extern Runtime* gRuntime;

void BuildMessage(
    std::vector<unsigned char>& buffer,
    ULONG command,
    UINT64 sessionId,
    UINT64 txId,
    ULONG diskHandle,
    ULONG payloadLength = 0);

bool ShouldStop(Runtime* runtime);
bool ShouldPost(Runtime* runtime);
bool WaitAllOperationsIdle(Runtime* runtime, DWORD timeoutMs);
void WaitBeforeLateAck(Runtime* runtime, DWORD delayMs);

bool InitializeMedia(Runtime* runtime);
void ReleaseMedia(Runtime* runtime);

HANDLE OpenControlDevice();
bool SendManagementCommand(
    HANDLE control,
    std::vector<unsigned char>& message,
    void* outputBuffer = nullptr,
    DWORD outputLength = 0,
    DWORD* transferredOut = nullptr);
bool QuerySession(HANDLE control, UINT64* sessionId);
bool SendHeartbeat(Runtime* runtime);
bool CreateDisk(Runtime* runtime);
bool RemoveDisk(Runtime* runtime);
bool SendStopResponse(Runtime* runtime, UINT32 attempt, LONG* outStatus);

bool BeginIoctl(Operation* operation);
bool PostReadBatch(Operation* operation);
bool PostWriteBatch(Operation* operation);
bool PostEventSlot(Operation* operation);
bool HandleReadBatchCompletion(Operation* operation);
bool HandleWriteBatchCompletion(Operation* operation);
bool HandleEventSlotCompletion(Operation* operation);

std::unique_ptr<Operation> CreateOperation(
    Runtime* runtime,
    OperationState state,
    ULONG groupId,
    SIZE_T outputSize);

bool RunCreateRemoveCycle(Runtime* runtime, UINT32 cycleIndex);
DWORD WINAPI CompletionWorker(void* context);
BOOL WINAPI ConsoleHandler(DWORD controlType);
void PrintCounters(const Runtime& runtime);
void FlushWriteAcks(Runtime* runtime);
void Cleanup(Runtime* runtime);
