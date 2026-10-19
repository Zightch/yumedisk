#pragma once

#include "common/ak_internal.h"

typedef struct AK_PROTOCOL_MESSAGE_BUFFER {
    PYUMEDISK_MESSAGE Message;
    DWORD Size;
} AK_PROTOCOL_MESSAGE_BUFFER;

typedef struct AK_PROTOCOL_ASYNC_IO {
    OVERLAPPED Overlapped;
    DWORD BytesTransferred;
    BOOLEAN Active;
} AK_PROTOCOL_ASYNC_IO;

/* Raw request submission. The control and disk command layers build on these;
   they stay here because they are the bottom of the protocol stack. */
AK_STATUS AkProtocolSendMessage(
    HANDLE file,
    AK_PROTOCOL_MESSAGE_BUFFER* buffer);

AK_STATUS AkProtocolSendShortCommand(
    HANDLE file,
    AK_PROTOCOL_MESSAGE_BUFFER* buffer);

AK_STATUS AkProtocolMessageAllocate(
    ULONG command,
    ULONG payload_length,
    ULONG capacity_payload_length,
    AK_PROTOCOL_MESSAGE_BUFFER* out_buffer);

void AkProtocolMessageRelease(
    AK_PROTOCOL_MESSAGE_BUFFER* buffer);

AK_STATUS AkProtocolMessageReset(
    AK_PROTOCOL_MESSAGE_BUFFER* buffer,
    ULONG command,
    ULONG payload_length,
    UINT64 session_id,
    UINT64 tx_id,
    ULONG target_id,
    ULONG flags);

ULONG AkProtocolWriteAckBatchPayloadSize(
    UINT32 range_count);

AK_STATUS AkProtocolPrepareReadBatch(
    AK_PROTOCOL_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT32 target_id,
    UINT64 tx_id,
    const YUMEDISK_READ_BATCH_ACK* acks,
    UINT32 ack_count,
    UINT32 slot_count,
    UINT32 group_id);

AK_STATUS AkProtocolFlushReadBatches(
    HANDLE file,
    UINT64 session_id,
    UINT32 target_id);

AK_STATUS AkProtocolPrepareWriteBatch(
    AK_PROTOCOL_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT32 target_id,
    UINT64 tx_id,
    UINT32 slot_count,
    UINT32 slot_capacity,
    UINT32 group_id,
    const YUMEDISK_WRITE_ACK_RANGE* ack_ranges,
    UINT32 ack_count);

AK_STATUS AkProtocolFlushWriteBatches(
    HANDLE file,
    UINT64 session_id,
    UINT32 target_id);

AK_STATUS AkProtocolPreparePostWriteSlot(
    AK_PROTOCOL_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT32 target_id,
    UINT64 tx_id);

AK_STATUS AkProtocolPreparePostEventSlot(
    AK_PROTOCOL_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT32 target_id,
    UINT64 tx_id);

AK_STATUS AkProtocolPrepareWriteAckBatch(
    AK_PROTOCOL_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT32 target_id,
    const YUMEDISK_WRITE_ACK_RANGE* ranges,
    UINT32 range_count);

AK_STATUS AkProtocolAsyncIoInitialize(
    AK_PROTOCOL_ASYNC_IO* async_io);

void AkProtocolAsyncIoDestroy(
    AK_PROTOCOL_ASYNC_IO* async_io);

AK_STATUS AkProtocolAsyncIoBegin(
    HANDLE file,
    void* input_buffer,
    DWORD input_buffer_size,
    void* output_buffer,
    DWORD output_buffer_size,
    AK_PROTOCOL_ASYNC_IO* async_io);

AK_STATUS AkProtocolAsyncIoWait(
    AK_PROTOCOL_ASYNC_IO* async_io,
    DWORD timeout_ms);

AK_STATUS AkProtocolAsyncIoFinish(
    HANDLE file,
    AK_PROTOCOL_ASYNC_IO* async_io,
    DWORD* out_bytes_transferred);

AK_STATUS AkProtocolAsyncIoCancel(
    HANDLE file,
    AK_PROTOCOL_ASYNC_IO* async_io);
