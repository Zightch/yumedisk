#pragma once

#include "disk/internal.h"

typedef struct AK_WRITE_ACK_FLUSH_CONTEXT {
    AK_PROTOCOL_ASYNC_IO AsyncIo;
    AK_PROTOCOL_MESSAGE_BUFFER RequestBuffer;
    YUMEDISK_WRITE_ACK_RANGE* Ranges;
    UINT32 RangeCount;
    UINT32 RangeCapacity;
    DWORD RetryTick;
    BOOLEAN Active;
    BOOLEAN HasPayload;
} AK_WRITE_ACK_FLUSH_CONTEXT;

AK_STATUS AkDiskEnqueueWriteAckRange(
    AK_DISK* disk,
    const YUMEDISK_WRITE_ACK_RANGE* range);

void AkDiskClearPendingWriteAcks(
    AK_DISK* disk);

AK_STATUS AkDiskHandleWriteAckFlushCompletion(
    AK_DISK* disk,
    HANDLE control_file,
    AK_WRITE_ACK_FLUSH_CONTEXT* ack_context);

DWORD WINAPI AkDiskWriteAckFlusherThreadProc(
    LPVOID context);
