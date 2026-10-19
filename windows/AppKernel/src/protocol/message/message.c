#include "protocol/message/message.h"

#include <setupapi.h>
#include <string.h>

AK_STATUS AkProtocolSendMessage(
    HANDLE file,
    AK_PROTOCOL_MESSAGE_BUFFER* buffer);

static AK_STATUS AkProtocolValidateMessageBuffer(
    const AK_PROTOCOL_MESSAGE_BUFFER* buffer,
    ULONG payload_length)
{
    size_t minimum_size;

    if ((buffer == NULL) || (buffer->Message == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    minimum_size = (size_t)YUMEDISK_MESSAGE_BASE_SIZE + (size_t)payload_length;
    if ((size_t)buffer->Size < minimum_size) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    return AK_STATUS_SUCCESS;
}

AK_STATUS AkProtocolMessageAllocate(
    ULONG command,
    ULONG payload_length,
    ULONG capacity_payload_length,
    AK_PROTOCOL_MESSAGE_BUFFER* out_buffer)
{
    size_t total_size;
    PYUMEDISK_MESSAGE message;

    if (out_buffer == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    out_buffer->Message = NULL;
    out_buffer->Size = 0u;

    if (capacity_payload_length < payload_length) {
        capacity_payload_length = payload_length;
    }

    total_size = (size_t)YUMEDISK_MESSAGE_BASE_SIZE + (size_t)capacity_payload_length;
    if (total_size > (size_t)MAXDWORD) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    message = (PYUMEDISK_MESSAGE)AkAllocZero(total_size);
    if (message == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    message->Header.Size = (ULONG)total_size;
    message->Header.Command = command;
    message->Header.Status = AK_STATUS_SUCCESS;
    message->Header.Reserved0 = 0u;
    message->Header.SessionId = 0ull;
    message->Header.TxId = 0ull;
    message->Header.TargetId = 0u;
    message->Header.Flags = 0u;
    message->Header.PayloadLength = payload_length;
    message->Header.Reserved1 = 0u;

    out_buffer->Message = message;
    out_buffer->Size = (DWORD)total_size;
    return AK_STATUS_SUCCESS;
}

void AkProtocolMessageRelease(
    AK_PROTOCOL_MESSAGE_BUFFER* buffer)
{
    if (buffer == NULL) {
        return;
    }

    AkFree(buffer->Message);
    buffer->Message = NULL;
    buffer->Size = 0u;
}

AK_STATUS AkProtocolMessageReset(
    AK_PROTOCOL_MESSAGE_BUFFER* buffer,
    ULONG command,
    ULONG payload_length,
    UINT64 session_id,
    UINT64 tx_id,
    ULONG target_id,
    ULONG flags)
{
    AK_STATUS status;

    status = AkProtocolValidateMessageBuffer(buffer, payload_length);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    (void)memset(buffer->Message, 0, buffer->Size);
    buffer->Message->Header.Size = buffer->Size;
    buffer->Message->Header.Command = command;
    buffer->Message->Header.Status = AK_STATUS_SUCCESS;
    buffer->Message->Header.Reserved0 = 0u;
    buffer->Message->Header.SessionId = session_id;
    buffer->Message->Header.TxId = tx_id;
    buffer->Message->Header.TargetId = target_id;
    buffer->Message->Header.Flags = flags;
    buffer->Message->Header.PayloadLength = payload_length;
    buffer->Message->Header.Reserved1 = 0u;
    return AK_STATUS_SUCCESS;
}

ULONG AkProtocolWriteAckBatchPayloadSize(
    UINT32 range_count)
{
    if (range_count == 0u) {
        return 0u;
    }

    return YUMEDISK_WRITE_ACK_BATCH_SIZE(range_count);
}

AK_STATUS AkProtocolPrepareReadBatch(
    AK_PROTOCOL_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT32 target_id,
    UINT64 tx_id,
    const YUMEDISK_READ_BATCH_ACK* acks,
    UINT32 ack_count,
    UINT32 slot_count,
    UINT32 group_id)
{
    ULONG payload_length;
    PYUMEDISK_READ_BATCH payload;
    AK_STATUS status;

    if ((ack_count > YUMEDISK_READ_BATCH_MAX_ACKS) ||
        (slot_count > YUMEDISK_READ_BATCH_MAX_SLOTS) ||
        ((ack_count != 0u) && (acks == NULL))) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    payload_length = (ULONG)YUMEDISK_READ_BATCH_SIZE(ack_count);
    status = AkProtocolMessageReset(
        request,
        YumeDiskCommandReadBatch,
        payload_length,
        session_id,
        tx_id,
        target_id,
        0u);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    /* KernelVa and Capacity are filled in by the KMDF from the output buffer of
       this request; the app is not allowed to know either value. */
    payload = (PYUMEDISK_READ_BATCH)request->Message->Payload;
    payload->KernelVa = 0ull;
    payload->Capacity = 0u;
    payload->AckCount = ack_count;
    payload->SlotCount = slot_count;
    payload->GroupId = group_id;

    if (ack_count != 0u) {
        (void)memcpy(
            payload + 1,
            acks,
            (size_t)ack_count * sizeof(YUMEDISK_READ_BATCH_ACK));
    }

    return AK_STATUS_SUCCESS;
}

AK_STATUS AkProtocolFlushReadBatches(
    HANDLE file,
    UINT64 session_id,
    UINT32 target_id)
{
    AK_PROTOCOL_MESSAGE_BUFFER buffer;
    AK_STATUS status;

    /* The output buffer only has to hold a RESULT record; the message buffer is
       at least YUMEDISK_MESSAGE_BASE_SIZE bytes, which covers it. */
    status = AkProtocolMessageAllocate(
        YumeDiskCommandReadBatch,
        (ULONG)YUMEDISK_READ_BATCH_BASE_SIZE,
        (ULONG)YUMEDISK_READ_BATCH_BASE_SIZE,
        &buffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolPrepareReadBatch(
        &buffer,
        session_id,
        target_id,
        0ull,
        NULL,
        0u,
        0u,
        0u);
    if (status == AK_STATUS_SUCCESS) {
        status = AkProtocolSendMessage(file, &buffer);
    }

    AkProtocolMessageRelease(&buffer);
    return status;
}

AK_STATUS AkProtocolPrepareWriteBatch(
    AK_PROTOCOL_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT32 target_id,
    UINT64 tx_id,
    UINT32 slot_count,
    UINT32 slot_capacity,
    UINT32 group_id,
    const YUMEDISK_WRITE_ACK_RANGE* ack_ranges,
    UINT32 ack_count)
{
    PYUMEDISK_WRITE_BATCH payload;
    AK_STATUS status;

    if ((slot_count > YUMEDISK_WRITE_BATCH_MAX_SLOTS) ||
        (ack_count > YUMEDISK_WRITE_BATCH_MAX_ACKS) ||
        ((slot_count != 0u) &&
         (slot_capacity < (UINT32)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE)) ||
        ((ack_count != 0u) && (ack_ranges == NULL))) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkProtocolMessageReset(
        request,
        YumeDiskCommandWriteBatch,
        (ULONG)YUMEDISK_WRITE_BATCH_REQUEST_SIZE(ack_count),
        session_id,
        tx_id,
        target_id,
        0u);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    /* KernelVa and Capacity come from the output buffer of this request; the
       app is not allowed to know either value. */
    payload = (PYUMEDISK_WRITE_BATCH)request->Message->Payload;
    payload->KernelVa = 0ull;
    payload->Capacity = 0u;
    payload->SlotCount = slot_count;
    payload->SlotCapacity = slot_capacity;
    payload->GroupId = group_id;
    payload->AckCount = ack_count;

    if (ack_count != 0u) {
        (void)memcpy(
            payload + 1,
            ack_ranges,
            (size_t)ack_count * sizeof(YUMEDISK_WRITE_ACK_RANGE));
    }

    return AK_STATUS_SUCCESS;
}

AK_STATUS AkProtocolFlushWriteBatches(
    HANDLE file,
    UINT64 session_id,
    UINT32 target_id)
{
    AK_PROTOCOL_MESSAGE_BUFFER buffer;
    AK_STATUS status;

    /* SlotCount == 0 is the flush; the output buffer only has to hold a RESULT
       record, which the message buffer always does. */
    status = AkProtocolMessageAllocate(
        YumeDiskCommandWriteBatch,
        (ULONG)YUMEDISK_WRITE_BATCH_BASE_SIZE,
        (ULONG)YUMEDISK_WRITE_BATCH_BASE_SIZE,
        &buffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolPrepareWriteBatch(
        &buffer,
        session_id,
        target_id,
        0ull,
        0u,
        0u,
        0u,
        NULL,
        0u);
    if (status == AK_STATUS_SUCCESS) {
        status = AkProtocolSendMessage(file, &buffer);
    }

    AkProtocolMessageRelease(&buffer);
    return status;
}

AK_STATUS AkProtocolPreparePostWriteSlot(
    AK_PROTOCOL_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT32 target_id,
    UINT64 tx_id)
{
    return AkProtocolMessageReset(
        request,
        YumeDiskCommandPostWriteSlot,
        0u,
        session_id,
        tx_id,
        target_id,
        0u);
}

AK_STATUS AkProtocolPreparePostEventSlot(
    AK_PROTOCOL_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT32 target_id,
    UINT64 tx_id)
{
    return AkProtocolMessageReset(
        request,
        YumeDiskCommandPostEventSlot,
        0u,
        session_id,
        tx_id,
        target_id,
        0u);
}

AK_STATUS AkProtocolPrepareWriteAckBatch(
    AK_PROTOCOL_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT32 target_id,
    const YUMEDISK_WRITE_ACK_RANGE* ranges,
    UINT32 range_count)
{
    ULONG payload_length;
    PYUMEDISK_WRITE_ACK_BATCH payload;
    AK_STATUS status;

    payload_length = AkProtocolWriteAckBatchPayloadSize(range_count);
    status = AkProtocolMessageReset(
        request,
        YumeDiskCommandWriteAckBatch,
        payload_length,
        session_id,
        0ull,
        target_id,
        0u);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    if (range_count == 0u) {
        return AK_STATUS_SUCCESS;
    }

    if (ranges == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    payload = (PYUMEDISK_WRITE_ACK_BATCH)request->Message->Payload;
    payload->RangeCount = range_count;
    payload->Reserved = 0u;
    (void)memcpy(
        payload->Ranges,
        ranges,
        (size_t)range_count * sizeof(YUMEDISK_WRITE_ACK_RANGE));
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkProtocolAsyncIoInitialize(
    AK_PROTOCOL_ASYNC_IO* async_io)
{
    if (async_io == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    (void)memset(async_io, 0, sizeof(*async_io));
    async_io->Overlapped.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (async_io->Overlapped.hEvent == NULL) {
        return AkFromWin32Error(GetLastError());
    }

    async_io->BytesTransferred = 0u;
    async_io->Active = FALSE;
    return AK_STATUS_SUCCESS;
}

void AkProtocolAsyncIoDestroy(
    AK_PROTOCOL_ASYNC_IO* async_io)
{
    if (async_io == NULL) {
        return;
    }

    if (async_io->Overlapped.hEvent != NULL) {
        CloseHandle(async_io->Overlapped.hEvent);
        async_io->Overlapped.hEvent = NULL;
    }

    async_io->BytesTransferred = 0u;
    async_io->Active = FALSE;
}

AK_STATUS AkProtocolAsyncIoBegin(
    HANDLE file,
    void* input_buffer,
    DWORD input_buffer_size,
    void* output_buffer,
    DWORD output_buffer_size,
    AK_PROTOCOL_ASYNC_IO* async_io)
{
    HANDLE event_handle;
    OVERLAPPED reset_overlapped;
    DWORD transferred;
    BOOL ok;
    DWORD error;

    if ((file == NULL) || (file == INVALID_HANDLE_VALUE) || (async_io == NULL) ||
        (async_io->Overlapped.hEvent == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    event_handle = async_io->Overlapped.hEvent;
    (void)memset(&reset_overlapped, 0, sizeof(reset_overlapped));
    reset_overlapped.hEvent = event_handle;
    async_io->Overlapped = reset_overlapped;
    async_io->BytesTransferred = 0u;
    async_io->Active = FALSE;
    ResetEvent(event_handle);

    transferred = 0u;
    ok = DeviceIoControl(
        file,
        IOCTL_YUMEDISK_APP_COMMAND,
        input_buffer,
        input_buffer_size,
        output_buffer,
        output_buffer_size,
        &transferred,
        &async_io->Overlapped);
    if (ok) {
        async_io->BytesTransferred = transferred;
        async_io->Active = TRUE;
        SetEvent(event_handle);
        return AK_STATUS_SUCCESS;
    }

    error = GetLastError();
    if (error == ERROR_IO_PENDING) {
        async_io->Active = TRUE;
        return AK_STATUS_SUCCESS;
    }

    return AkFromWin32Error(error);
}

AK_STATUS AkProtocolAsyncIoWait(
    AK_PROTOCOL_ASYNC_IO* async_io,
    DWORD timeout_ms)
{
    DWORD wait_status;

    if ((async_io == NULL) || (async_io->Overlapped.hEvent == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    wait_status = WaitForSingleObject(async_io->Overlapped.hEvent, timeout_ms);
    if (wait_status == WAIT_OBJECT_0) {
        return AK_STATUS_SUCCESS;
    }

    if (wait_status == WAIT_TIMEOUT) {
        return AK_STATUS_TIMEOUT;
    }

    return AkFromWin32Error(GetLastError());
}

AK_STATUS AkProtocolAsyncIoFinish(
    HANDLE file,
    AK_PROTOCOL_ASYNC_IO* async_io,
    DWORD* out_bytes_transferred)
{
    DWORD transferred;
    BOOL ok;
    DWORD error;

    if ((file == NULL) || (file == INVALID_HANDLE_VALUE) || (async_io == NULL) ||
        (async_io->Overlapped.hEvent == NULL) || !async_io->Active) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    transferred = 0u;
    ok = GetOverlappedResult(file, &async_io->Overlapped, &transferred, FALSE);
    if (ok) {
        async_io->BytesTransferred = transferred;
        async_io->Active = FALSE;
        if (out_bytes_transferred != NULL) {
            *out_bytes_transferred = transferred;
        }
        return AK_STATUS_SUCCESS;
    }

    error = GetLastError();
    if (error == ERROR_IO_INCOMPLETE) {
        return AK_STATUS_TIMEOUT;
    }

    async_io->Active = FALSE;
    return AkFromWin32Error(error);
}

AK_STATUS AkProtocolAsyncIoCancel(
    HANDLE file,
    AK_PROTOCOL_ASYNC_IO* async_io)
{
    BOOL ok;
    DWORD error;

    if ((file == NULL) || (file == INVALID_HANDLE_VALUE) || (async_io == NULL) ||
        (async_io->Overlapped.hEvent == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    ok = CancelIoEx(file, &async_io->Overlapped);
    if (ok) {
        return AK_STATUS_SUCCESS;
    }

    error = GetLastError();
    if (error == ERROR_NOT_FOUND) {
        return AK_STATUS_NOT_FOUND;
    }

    return AkFromWin32Error(error);
}

AK_STATUS AkProtocolSendMessage(
    HANDLE file,
    AK_PROTOCOL_MESSAGE_BUFFER* buffer)
{
    OVERLAPPED overlapped;
    HANDLE event_handle;
    DWORD bytes_returned;
    BOOL ok;
    DWORD error;
    AK_STATUS status;

    if ((file == NULL) || (file == INVALID_HANDLE_VALUE) || (buffer == NULL) || (buffer->Message == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    event_handle = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (event_handle == NULL) {
        return AkFromWin32Error(GetLastError());
    }

    (void)memset(&overlapped, 0, sizeof(overlapped));
    overlapped.hEvent = event_handle;
    bytes_returned = 0u;
    error = ERROR_SUCCESS;
    ok = DeviceIoControl(
        file,
        IOCTL_YUMEDISK_APP_COMMAND,
        buffer->Message,
        buffer->Size,
        buffer->Message,
        buffer->Size,
        &bytes_returned,
        &overlapped);
    if (!ok) {
        error = GetLastError();
        if (error == ERROR_IO_PENDING) {
            ok = GetOverlappedResult(file, &overlapped, &bytes_returned, TRUE);
            if (!ok) {
                error = GetLastError();
            }
        }
    }

    status = AK_STATUS_SUCCESS;
    if (!ok) {
        status = AkFromWin32Error(error);
    }

    CloseHandle(event_handle);
    return status;
}

AK_STATUS AkProtocolSendShortCommand(
    HANDLE file,
    AK_PROTOCOL_MESSAGE_BUFFER* buffer)
{
    AK_STATUS status;

    status = AkProtocolSendMessage(file, buffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    if (buffer->Message->Header.Status != AK_STATUS_SUCCESS) {
        return buffer->Message->Header.Status;
    }

    return AK_STATUS_SUCCESS;
}

