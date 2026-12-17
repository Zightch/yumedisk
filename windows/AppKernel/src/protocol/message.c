#include "protocol/protocol.h"

AK_STATUS AkProtocolMessageAllocate(
    ULONG payload_capacity,
    AK_MESSAGE_BUFFER* out_buffer)
{
    size_t total_size;
    PYUMEDISK_MESSAGE message;

    if (out_buffer == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    out_buffer->Message = NULL;
    out_buffer->Size = 0u;

    if (payload_capacity > MAXDWORD - (ULONG)YUMEDISK_MESSAGE_BASE_SIZE) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    total_size = (size_t)YUMEDISK_MESSAGE_BASE_SIZE + payload_capacity;
    message = (PYUMEDISK_MESSAGE)AkAllocZero(total_size);
    if (message == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    out_buffer->Message = message;
    out_buffer->Size = (DWORD)total_size;
    return AK_STATUS_SUCCESS;
}

void AkProtocolMessageRelease(
    AK_MESSAGE_BUFFER* buffer)
{
    if (buffer == NULL) {
        return;
    }

    AkFree(buffer->Message);
    buffer->Message = NULL;
    buffer->Size = 0u;
}

static AK_STATUS AkProtocolResetHeader(
    AK_MESSAGE_BUFFER* buffer,
    ULONG command,
    ULONG payload_length,
    UINT64 session_id,
    UINT64 tx_id,
    ULONG disk_handle)
{
    const ULONG base = (ULONG)YUMEDISK_MESSAGE_BASE_SIZE;
    if ((buffer == NULL) || (buffer->Message == NULL) ||
        (buffer->Size < base) || (payload_length > buffer->Size - base)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    /* 只刷新信封，保留已构造的 ACK；异步提交不带上未使用的尾部。 */
    (void)memset(&buffer->Message->Header, 0, sizeof(YUMEDISK_HEADER));
    buffer->Message->Header.Size = base + payload_length;
    buffer->Message->Header.Command = command;
    buffer->Message->Header.Status = AK_STATUS_SUCCESS;
    buffer->Message->Header.SessionId = session_id;
    buffer->Message->Header.TxId = tx_id;
    buffer->Message->Header.DiskHandle = disk_handle;
    buffer->Message->Header.PayloadLength = payload_length;
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkProtocolAsyncIoInitialize(
    AK_ASYNC_IO* async_io)
{
    if (async_io == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    (void)memset(async_io, 0, sizeof(*async_io));
    async_io->Overlapped.hEvent = AkCreateManualEvent();
    if (async_io->Overlapped.hEvent == NULL) {
        return AkStatusFromWin32(GetLastError());
    }
    return AK_STATUS_SUCCESS;
}

void AkProtocolAsyncIoDestroy(
    AK_ASYNC_IO* async_io)
{
    if (async_io == NULL) {
        return;
    }

    if (async_io->Overlapped.hEvent != NULL) {
        CloseHandle(async_io->Overlapped.hEvent);
        async_io->Overlapped.hEvent = NULL;
    }
    async_io->Active = FALSE;
}

AK_STATUS AkProtocolAsyncIoBegin(
    HANDLE file,
    const AK_MESSAGE_BUFFER* request,
    void* output_buffer,
    DWORD output_buffer_size,
    AK_ASYNC_IO* async_io)
{
    HANDLE event_handle;
    OVERLAPPED reset_overlapped;
    DWORD transferred;
    BOOL ok;
    DWORD error;

    if ((file == NULL) || (file == INVALID_HANDLE_VALUE) ||
        (async_io == NULL) || (async_io->Overlapped.hEvent == NULL) || async_io->Active ||
        (request == NULL) || (request->Message == NULL) ||
        (request->Message->Header.Size > request->Size)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    event_handle = async_io->Overlapped.hEvent;
    (void)memset(&reset_overlapped, 0, sizeof(reset_overlapped));
    reset_overlapped.hEvent = event_handle;
    async_io->Overlapped = reset_overlapped;
    (void)ResetEvent(event_handle);

    transferred = 0u;
    ok = DeviceIoControl(
        file,
        IOCTL_YUMEDISK_APP_COMMAND,
        request->Message,
        request->Message->Header.Size,
        output_buffer,
        output_buffer_size,
        &transferred,
        &async_io->Overlapped);
    if (ok) {
        async_io->Active = TRUE;
        SetEvent(event_handle);
        return AK_STATUS_SUCCESS;
    }

    error = GetLastError();
    if (error == ERROR_IO_PENDING) {
        async_io->Active = TRUE;
        return AK_STATUS_SUCCESS;
    }

    return AkStatusFromWin32(error);
}

AK_STATUS AkProtocolAsyncIoFinish(
    HANDLE file,
    AK_ASYNC_IO* async_io,
    DWORD* out_bytes_transferred)
{
    DWORD transferred;
    BOOL ok;

    if ((file == NULL) || (file == INVALID_HANDLE_VALUE) ||
        (async_io == NULL) || (async_io->Overlapped.hEvent == NULL) ||
        !async_io->Active) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    /* Cancellation is only a request. Keep the OVERLAPPED and output live
       until the original operation reports its terminal result. */
    ok = GetOverlappedResult(file, &async_io->Overlapped, &transferred, TRUE);
    async_io->Active = FALSE;
    if (!ok) {
        return AkStatusFromWin32(GetLastError());
    }
    if (out_bytes_transferred != NULL) {
        *out_bytes_transferred = transferred;
    }
    return AK_STATUS_SUCCESS;
}

void AkProtocolAsyncIoCancel(HANDLE file, AK_ASYNC_IO* async_io)
{
    if (async_io->Active) {
        (void)CancelIoEx(file, &async_io->Overlapped);
    }
}

static AK_STATUS AkProtocolSendMessage(
    HANDLE file,
    AK_MESSAGE_BUFFER* buffer,
    DWORD* out_bytes)
{
    AK_ASYNC_IO async;
    AK_STATUS status;

    if (out_bytes != NULL) {
        *out_bytes = 0u;
    }
    if ((file == NULL) || (file == INVALID_HANDLE_VALUE) ||
        (buffer == NULL) || (buffer->Message == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkProtocolAsyncIoInitialize(&async);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }
    /* 原地收发，输入只含有效载荷。输出独立使用完整容量。 */
    buffer->Message->Header.Size = (ULONG)YUMEDISK_MESSAGE_BASE_SIZE + buffer->Message->Header.PayloadLength;
    status = AkProtocolAsyncIoBegin(file, buffer, buffer->Message, buffer->Size, &async);
    if (status == AK_STATUS_SUCCESS) {
        DWORD returned = 0;
        status = AkProtocolAsyncIoFinish(file, &async, &returned);
        if (out_bytes != NULL) {
            *out_bytes = returned;
        } else if (status == AK_STATUS_SUCCESS && returned != buffer->Size) {
            /* Zero-slot flush completes like every other mapped batch. */
            status = AK_STATUS_UNSUCCESSFUL;
        }
    }
    AkProtocolAsyncIoDestroy(&async);
    return status;
}

AK_STATUS AkProtocolValidateReply(const YUMEDISK_HEADER* request,
    const YUMEDISK_HEADER* reply, DWORD capacity, DWORD returned)
{
    const BOOLEAN query = request->Command == YumeDiskCommandQueryKmdfInfo;
    const DWORD payload = query ? sizeof(YUMEDISK_KMDF_INFO) : 0;
    if (returned > capacity || returned != YUMEDISK_MESSAGE_BASE_SIZE + payload ||
        reply->Size != returned || reply->PayloadLength != payload ||
        reply->Command != request->Command || reply->TxId != request->TxId ||
        reply->DiskHandle != request->DiskHandle || reply->Flags != request->Flags ||
        reply->Reserved0 || reply->Reserved1 ||
        (query ? reply->SessionId == 0 : reply->SessionId != request->SessionId)) {
        return AK_STATUS_UNSUCCESSFUL;
    }
    return reply->Status;
}

_Static_assert(offsetof(AK_SHORT_COMMAND, Payload) == offsetof(YUMEDISK_MESSAGE, Payload),
    "short command payload offset");
_Static_assert(sizeof(YUMEDISK_HEADER) == offsetof(YUMEDISK_MESSAGE, Payload), "header size");

AK_STATUS AkProtocolSendShortCommand(HANDLE file, AK_SHORT_COMMAND* command)
{
    AK_MESSAGE_BUFFER buffer;
    DWORD returned = 0u;
    AK_STATUS status;
    const YUMEDISK_HEADER request = command->Header;
    const ULONG opcode = request.Command;
    ULONG capacity = command->Header.PayloadLength;

    if (capacity > sizeof(command->Payload)) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (opcode == YumeDiskCommandQueryKmdfInfo) {
        if (capacity != 0u) {
            return AK_STATUS_INVALID_PARAMETER;
        }
        capacity = sizeof(command->Payload.Info);
    }
    buffer.Message = &command->Message;
    buffer.Size = (DWORD)YUMEDISK_MESSAGE_BASE_SIZE + capacity;
    status = AkProtocolSendMessage(file, &buffer, &returned);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }
    /* CancelSlot completes with the IOCTL status and zero response bytes. */
    if (opcode == YumeDiskCommandCancelSlot) {
        return returned == 0 ? AK_STATUS_SUCCESS : AK_STATUS_UNSUCCESSFUL;
    }
    return AkProtocolValidateReply(&request, &command->Header, buffer.Size, returned);
}

AK_STATUS AkProtocolPrepareReadBatch(
    AK_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT32 disk_handle,
    UINT64 tx_id,
    UINT32 ack_count,
    UINT32 slot_count,
    UINT32 group_id)
{
    ULONG payload_length;
    PYUMEDISK_READ_BATCH payload;
    AK_STATUS status;

    if ((ack_count > YUMEDISK_READ_BATCH_MAX_ACKS) ||
        (slot_count > YUMEDISK_READ_BATCH_MAX_SLOTS)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    payload_length = (ULONG)YUMEDISK_READ_BATCH_SIZE(ack_count);
    status = AkProtocolResetHeader(
        request,
        YumeDiskCommandReadBatch,
        payload_length,
        session_id,
        tx_id,
        disk_handle);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    payload = (PYUMEDISK_READ_BATCH)request->Message->Payload;
    (void)memset(payload, 0, sizeof(*payload));
    payload->AckCount = ack_count;
    payload->SlotCount = slot_count;
    payload->GroupId = group_id;

    return AK_STATUS_SUCCESS;
}

AK_STATUS AkProtocolFlushReadBatches(
    HANDLE file,
    UINT64 session_id,
    UINT32 disk_handle)
{
    union {
        BYTE Storage[sizeof(YUMEDISK_HEADER) + sizeof(YUMEDISK_READ_BATCH)];
        YUMEDISK_MESSAGE Message;
    } flush = {0};
    AK_MESSAGE_BUFFER buffer = {&flush.Message, sizeof(flush.Storage)};
    AK_STATUS status = AkProtocolPrepareReadBatch(&buffer, session_id, disk_handle, 0, 0, 0, 0);
    return status == AK_STATUS_SUCCESS ? AkProtocolSendMessage(file, &buffer, NULL) : status;
}

AK_STATUS AkProtocolFlushWriteBatches(
    HANDLE file, UINT64 session_id, UINT32 disk_handle, AK_WRITE_FLUSH* flush)
{
    /* 输出至少容纳完整结果头，不能缩到零槽请求正文的大小。 */
    AK_MESSAGE_BUFFER buffer = {&flush->Message, sizeof(flush->Storage)};
    AK_STATUS status = AkProtocolPrepareWriteBatch(&buffer, session_id, disk_handle, 0, 0, 0, 0, 0);
    return status == AK_STATUS_SUCCESS ? AkProtocolSendMessage(file, &buffer, NULL) : status;
}

AK_STATUS AkProtocolPrepareWriteBatch(
    AK_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT32 disk_handle,
    UINT64 tx_id,
    UINT32 slot_count,
    UINT32 slot_capacity,
    UINT32 group_id,
    UINT32 ack_count)
{
    PYUMEDISK_WRITE_BATCH payload;
    AK_STATUS status;

    if ((slot_count > YUMEDISK_WRITE_BATCH_MAX_SLOTS) ||
        (ack_count > YUMEDISK_WRITE_BATCH_MAX_ACKS) ||
        ((slot_count != 0u) &&
         (slot_capacity < (UINT32)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE))) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkProtocolResetHeader(
        request,
        YumeDiskCommandWriteBatch,
        (ULONG)YUMEDISK_WRITE_BATCH_REQUEST_SIZE(ack_count),
        session_id,
        tx_id,
        disk_handle);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    payload = (PYUMEDISK_WRITE_BATCH)request->Message->Payload;
    (void)memset(payload, 0, sizeof(*payload));
    payload->SlotCount = slot_count;
    payload->SlotCapacity = slot_capacity;
    payload->GroupId = group_id;
    payload->AckCount = ack_count;

    return AK_STATUS_SUCCESS;
}

AK_STATUS AkProtocolPreparePostEventSlot(
    AK_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT64 tx_id)
{
    AK_STATUS status;
    PYUMEDISK_EVENT_SLOT_DESCRIPTOR slot;

    status = AkProtocolResetHeader(
        request,
        YumeDiskCommandPostEventSlot,
        (ULONG)YUMEDISK_SUBMIT_EVENT_SLOT_BASE_SIZE,
        session_id,
        tx_id,
        0u);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    (void)memset(request->Message->Payload, 0, request->Size - YUMEDISK_MESSAGE_BASE_SIZE);
    slot = &((PYUMEDISK_SUBMIT_EVENT_SLOT)request->Message->Payload)->Slot;
    slot->SessionId = session_id;
    slot->SlotId = tx_id;
    return AK_STATUS_SUCCESS;
}
