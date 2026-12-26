#include "data/read.h"
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d failed: %s\n", __LINE__, #expr); return 1; \
} } while (0)

/* Use a local pipe to exercise both completion orders without a driver. */
static int TestAsyncSettlement(void)
{
    WCHAR name[96];
    AK_ASYNC_IO io;
    HANDLE reader, writer;
    DWORD bytes = 0;
    BYTE value = 0, sent = 42;
    HANDLE event;

    swprintf_s(name, _countof(name), L"\\\\.\\pipe\\AppKernelBatch-%lu", GetCurrentProcessId());
    reader = CreateNamedPipeW(name, PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED |
        FILE_FLAG_FIRST_PIPE_INSTANCE, PIPE_REJECT_REMOTE_CLIENTS, 1, 64, 64, 0, NULL);
    CHECK(reader != INVALID_HANDLE_VALUE);
    writer = CreateFileW(name, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(writer != INVALID_HANDLE_VALUE);
    CHECK(AkProtocolAsyncIoInitialize(&io) == AK_STATUS_SUCCESS);
    event = io.Overlapped.hEvent;

    CHECK(!ReadFile(reader, &value, 1, &bytes, &io.Overlapped) && GetLastError() == ERROR_IO_PENDING);
    io.Active = TRUE;
    AkProtocolAsyncIoCancel(reader, &io);
    CHECK(io.Active);
    CHECK(AkProtocolAsyncIoFinish(reader, &io, NULL) == AK_STATUS_CANCELLED);
    CHECK(!io.Active && AkProtocolAsyncIoFinish(reader, &io, NULL) == AK_STATUS_INVALID_PARAMETER);

    ZeroMemory(&io.Overlapped, sizeof(io.Overlapped));
    io.Overlapped.hEvent = event;
    CHECK(ResetEvent(event));
    CHECK(!ReadFile(reader, &value, 1, &bytes, &io.Overlapped) && GetLastError() == ERROR_IO_PENDING);
    io.Active = TRUE;
    CHECK(WriteFile(writer, &sent, 1, &bytes, NULL) && bytes == 1);
    CHECK(WaitForSingleObject(event, INFINITE) == WAIT_OBJECT_0);
    AkProtocolAsyncIoCancel(reader, &io);
    CHECK(AkProtocolAsyncIoFinish(reader, &io, &bytes) == AK_STATUS_SUCCESS);
    CHECK(!io.Active && bytes == 1 && value == sent);
    AkProtocolAsyncIoDestroy(&io);
    CloseHandle(writer);
    CloseHandle(reader);
    return 0;
}

static int TestReadOutputSize(void)
{
    AK_BATCH_CONTEXT batch = {0};
    const UINT32 base = AkReadPayloadBase(8);
    YUMEDISK_READ_BATCH_ACK* acks;
    batch.MaxSlotCount = 8;
    batch.SlotStride = 4096;
    batch.BufferCapacity = base + 8 * 4096;
    CHECK(AkProtocolMessageAllocate((ULONG)YUMEDISK_READ_BATCH_SIZE(3), &batch.Request) == AK_STATUS_SUCCESS);
    CHECK(AkReadOutputSize(&batch, 1) == base + 4096);
    batch.AckCount = 3;
    acks = AkProtocolReadAcks(&batch.Request);
    acks[0].PayloadOffset = base + 6 * 4096;
    acks[0].DataLength = 512;
    acks[1].PayloadOffset = base + 7 * 4096;
    acks[1].DataLength = 4096;
    acks[1].PayloadVa = 1;
    acks[2].PayloadOffset = MAXDWORD;
    CHECK(AkReadOutputSize(&batch, 1) == base + 6 * 4096 + 512);
    CHECK(AkReadOutputSize(&batch, 8) == batch.BufferCapacity);
    acks[2].DataLength = 512;
    CHECK(AkReadOutputSize(&batch, 1) == batch.BufferCapacity);
    AkProtocolMessageRelease(&batch.Request);
    return 0;
}

static int TestBatchRange(void)
{
    AK_DISK_PARAMS params = {0};
    params.SectorSize = 512;
    params.DiskSizeBytes = 4096;
    CHECK(AkBatchRangeValid(&params, 7, 512, 3584));
    CHECK(!AkBatchRangeValid(&params, 7, 513, 0));
    CHECK(!AkBatchRangeValid(&params, 7, 512, 3585));
    CHECK(!AkBatchRangeValid(&params, 1ull << 55, 512, 0));
    CHECK(AkBatchRangeValid(&params, 8, 0, 0));
    CHECK(!AkBatchRangeValid(&params, 8, 1, 0));
    return 0;
}

static int TestReply(void)
{
    const DWORD base = (DWORD)YUMEDISK_MESSAGE_BASE_SIZE;
    YUMEDISK_HEADER request = {0}, reply;
    request.Command = YumeDiskCommandRemoveDisk;
    request.SessionId = 19;
    request.DiskHandle = 3;
    request.TxId = 7;
    reply = request;
    reply.Size = base;
    CHECK(AkProtocolValidateReply(&request, &reply, base, base) == AK_STATUS_SUCCESS);
    CHECK(AkProtocolValidateReply(&request, &reply, base, base - 1) == AK_STATUS_UNSUCCESSFUL);
    CHECK(AkProtocolValidateReply(&request, &reply, base - 1, base) == AK_STATUS_UNSUCCESSFUL);
    CHECK(AkProtocolValidateReply(&request, &reply, base + 1, base + 1) == AK_STATUS_UNSUCCESSFUL);
#define MISMATCH(field) do { \
    ++reply.field; \
    CHECK(AkProtocolValidateReply(&request, &reply, base, base) == AK_STATUS_UNSUCCESSFUL); \
    --reply.field; \
} while (0)
    MISMATCH(Size);
    MISMATCH(Command);
    MISMATCH(SessionId);
    MISMATCH(TxId);
    MISMATCH(DiskHandle);
    MISMATCH(PayloadLength);
    MISMATCH(Flags);
    MISMATCH(Reserved0);
    MISMATCH(Reserved1);
#undef MISMATCH
    reply.Status = AK_STATUS_DEVICE_NOT_READY;
    CHECK(AkProtocolValidateReply(&request, &reply, base, base) == AK_STATUS_DEVICE_NOT_READY);
    request.Command = YumeDiskCommandQueryKmdfInfo;
    request.SessionId = request.DiskHandle = 0;
    reply = request;
    reply.PayloadLength = sizeof(ULONG);
    reply.Size = base + reply.PayloadLength;
    CHECK(AkProtocolValidateReply(&request, &reply, reply.Size, reply.Size) == AK_STATUS_UNSUCCESSFUL);
    reply.PayloadLength = sizeof(YUMEDISK_KMDF_INFO);
    reply.Size = base + reply.PayloadLength;
    CHECK(AkProtocolValidateReply(&request, &reply, reply.Size, reply.Size) == AK_STATUS_UNSUCCESSFUL);
    reply.SessionId = 19;
    CHECK(AkProtocolValidateReply(&request, &reply, reply.Size, reply.Size) == AK_STATUS_SUCCESS);
    return 0;
}

int main(void)
{
    AK_MESSAGE_BUFFER request;
    const ULONG base = (ULONG)YUMEDISK_MESSAGE_BASE_SIZE;
    const UINT32 reads = YUMEDISK_READ_BATCH_MAX_ACKS;
    const UINT32 writes = YUMEDISK_WRITE_BATCH_MAX_ACKS;
    const UINT32 stride = (UINT32)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + 4096u;
    YUMEDISK_READ_BATCH* read;
    YUMEDISK_WRITE_BATCH* write;
    YUMEDISK_READ_BATCH_ACK* sources;
    YUMEDISK_WRITE_ACK_RANGE* targets;
    UINT32 i;

    CHECK(AkStatusFromWin32(ERROR_NOT_FOUND) == AK_STATUS_NOT_FOUND);
    CHECK(AkStatusFromWin32(ERROR_FILE_NOT_FOUND) == AK_STATUS_NOT_FOUND);
    CHECK(AkStatusFromWin32(ERROR_DEVICE_NOT_CONNECTED) == AK_STATUS_NOT_FOUND);
    CHECK(AkStatusFromWin32(ERROR_RETRY) == AK_STATUS_DEVICE_BUSY);
    CHECK(AkStatusFromWin32(ERROR_BUSY) == AK_STATUS_DEVICE_BUSY);
    CHECK(AkStatusFromWin32(ERROR_SHARING_VIOLATION) == AK_STATUS_SHARING_VIOLATION);
    CHECK(AkStatusFromWin32(ERROR_ACCESS_DENIED) == AK_STATUS_ACCESS_DENIED);
    CHECK(TestBatchRange() == 0);
    CHECK(TestReply() == 0);
    CHECK(TestAsyncSettlement() == 0);
    CHECK(TestReadOutputSize() == 0);
    CHECK(AkProtocolMessageAllocate(MAXDWORD, &request) == AK_STATUS_INVALID_PARAMETER);
    CHECK(request.Message == NULL && request.Size == 0);
    CHECK(AkProtocolMessageAllocate(
        (ULONG)YUMEDISK_READ_BATCH_SIZE(reads), &request) == AK_STATUS_SUCCESS);
    read = (YUMEDISK_READ_BATCH*)request.Message->Payload;
    sources = AkProtocolReadAcks(&request);
    CHECK((void*)sources == (void*)(read + 1));
    for (i = 0; i < reads; ++i) {
        sources[i].EventId = i + 1;
        sources[i].PayloadVa = 0x10000ull + i;
    }
    /* Retry with a new TxId and fewer slots; all previous ACKs still travel. */
    for (i = 1; i <= 2; ++i) {
        read->KernelVa = 123;
        CHECK(AkProtocolPrepareReadBatch(&request, 7, 9, i, reads, 3 - i, 4) == AK_STATUS_SUCCESS);
        CHECK(request.Message->Header.TxId == i && request.Message->Header.Size == request.Size);
        CHECK(read->KernelVa == 0 && read->SlotCount == 3 - i && read->AckCount == reads);
        CHECK(sources[0].EventId == 1 && sources[reads - 1].PayloadVa == 0x10000ull + reads - 1);
    }
    CHECK(AkProtocolPrepareReadBatch(&request, 7, 9, 3, 1, 1, 4) == AK_STATUS_SUCCESS);
    CHECK(request.Message->Header.Size == base + YUMEDISK_READ_BATCH_SIZE(1));
    CHECK(AkProtocolPrepareReadBatch(&request, 7, 9, 4, reads + 1, 1, 4) == AK_STATUS_INVALID_PARAMETER);
    CHECK(AkProtocolPrepareReadBatch(&request, 7, 9, 0, 0, 0, 0) == AK_STATUS_SUCCESS);
    CHECK(request.Message->Header.Size == base + sizeof(*read) && read->AckCount == 0);
    AkProtocolMessageRelease(&request);

    CHECK(AkProtocolMessageAllocate(
        (ULONG)YUMEDISK_WRITE_BATCH_REQUEST_SIZE(writes), &request) == AK_STATUS_SUCCESS);
    write = (YUMEDISK_WRITE_BATCH*)request.Message->Payload;
    targets = AkProtocolWriteAcks(&request);
    CHECK((void*)targets == (void*)(write + 1));
    targets[0].EventId = 42;
    targets[writes - 1].MediaVa = 1234;
    CHECK(AkProtocolPrepareWriteBatch(&request, 7, 9, 1, 2, stride, 4, writes) == AK_STATUS_SUCCESS);
    CHECK(write->AckCount == writes && targets[writes - 1].MediaVa == 1234);
    CHECK(AkProtocolPrepareWriteBatch(&request, 7, 9, 2, 1, stride, 4, 1) == AK_STATUS_SUCCESS);
    CHECK(write->AckCount == 1 && targets[0].EventId == 42);
    CHECK(request.Message->Header.Size == base + YUMEDISK_WRITE_BATCH_REQUEST_SIZE(1));
    CHECK(AkProtocolPrepareWriteBatch(&request, 7, 9, 3, 1, stride, 4, writes) == AK_STATUS_SUCCESS);
    CHECK(request.Message->Header.Size == request.Size);
    CHECK(AkProtocolPrepareWriteBatch(&request, 7, 9, 4, 1, 0, 4, 1) == AK_STATUS_INVALID_PARAMETER);
    CHECK(AkProtocolPrepareWriteBatch(&request, 7, 9, 0, 0, 0, 0, 0) == AK_STATUS_SUCCESS);
    CHECK(write->SlotCapacity == 0 && write->AckCount == 0 && write->SlotCount == 0);
    CHECK(AkProtocolPreparePostEventSlot(&request, 7, 42) == AK_STATUS_SUCCESS);
    CHECK(request.Message->Header.TxId == 42 && request.Message->Header.DiskHandle == 0);
    CHECK(((YUMEDISK_SUBMIT_EVENT_SLOT*)request.Message->Payload)->Slot.SlotId == 42);
    CHECK(targets[writes - 1].MediaVa == 0);
    AkProtocolMessageRelease(&request);

    CHECK(AkProtocolMessageAllocate(
        sizeof(*read), &request) == AK_STATUS_SUCCESS);
    CHECK(AkProtocolPrepareReadBatch(&request, 7, 9, 1, 1, 1, 4) == AK_STATUS_INVALID_PARAMETER);
    CHECK(AkProtocolPrepareWriteBatch(&request, 7, 9, 1, 1, stride, 4, 1) == AK_STATUS_INVALID_PARAMETER);
    AkProtocolMessageRelease(&request);
    return 0;
}
