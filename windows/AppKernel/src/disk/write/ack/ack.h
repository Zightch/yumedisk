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

/* 入队路径不再逐条唤醒刷写线程：一个批的所有槽先全部入队，再叫一次，
   否则刷写线程会在批还没落完时被叫醒，把一批 ack 拆成好几条控制命令
   （实测平均每条只有 3.2 个 range）。 */
void AkDiskSignalWriteAckFlusher(
    AK_DISK* disk);

void AkDiskClearPendingWriteAcks(
    AK_DISK* disk);

AK_STATUS AkDiskHandleWriteAckFlushCompletion(
    AK_DISK* disk,
    HANDLE control_file,
    AK_WRITE_ACK_FLUSH_CONTEXT* ack_context);

DWORD WINAPI AkDiskWriteAckFlusherThreadProc(
    LPVOID context);
