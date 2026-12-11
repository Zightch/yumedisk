#pragma once

#include "common/internal.h"

typedef struct AK_MESSAGE_BUFFER {
    PYUMEDISK_MESSAGE Message;
    DWORD Size;
} AK_MESSAGE_BUFFER;

typedef struct AK_ASYNC_IO {
    OVERLAPPED Overlapped;
    DWORD BytesTransferred;
    BOOLEAN Active;
} AK_ASYNC_IO;

AK_STATUS AkProtocolMessageAllocate(
    ULONG command,
    ULONG payload_length,
    ULONG capacity_payload_length,
    AK_MESSAGE_BUFFER* out_buffer);

void AkProtocolMessageRelease(
    AK_MESSAGE_BUFFER* buffer);

AK_STATUS AkProtocolMessageReset(
    AK_MESSAGE_BUFFER* buffer,
    ULONG command,
    ULONG payload_length,
    UINT64 session_id,
    UINT64 tx_id,
    ULONG target_id,
    ULONG flags);

AK_STATUS AkProtocolAsyncIoInitialize(
    AK_ASYNC_IO* async_io);

void AkProtocolAsyncIoDestroy(
    AK_ASYNC_IO* async_io);

AK_STATUS AkProtocolAsyncIoBegin(
    HANDLE file,
    void* input_buffer,
    DWORD input_buffer_size,
    void* output_buffer,
    DWORD output_buffer_size,
    AK_ASYNC_IO* async_io);

AK_STATUS AkProtocolAsyncIoFinish(
    HANDLE file,
    AK_ASYNC_IO* async_io,
    DWORD* out_bytes_transferred);

AK_STATUS AkProtocolAsyncIoCancel(
    HANDLE file,
    AK_ASYNC_IO* async_io);

AK_STATUS AkProtocolSendMessage(
    HANDLE file,
    AK_MESSAGE_BUFFER* buffer);

AK_STATUS AkProtocolSendShortCommand(
    HANDLE file,
    AK_MESSAGE_BUFFER* buffer);

AK_STATUS AkProtocolOpenControlDevice(
    HANDLE* out_file);

AK_STATUS AkProtocolQueryKmdfInfo(
    HANDLE file,
    YUMEDISK_KMDF_INFO* out_info,
    UINT64* out_session_id);

AK_STATUS AkProtocolQueryScsiInfo(
    HANDLE file,
    YUMEDISK_SCSI_INFO* out_info);

AK_STATUS AkProtocolSendHeartbeat(
    HANDLE file,
    UINT64 session_id);

AK_STATUS AkProtocolRemoveAllDisks(
    HANDLE file,
    UINT64 session_id,
    ULONG flags);

AK_STATUS AkProtocolCreateDisk(
    HANDLE file,
    UINT64 session_id,
    const AK_DISK_PARAMS* params,
    UINT32 disk_handle);

AK_STATUS AkProtocolRemoveDisk(
    HANDLE file,
    UINT64 session_id,
    UINT32 disk_handle,
    ULONG flags);

AK_STATUS AkProtocolNotifyDataChanged(
    HANDLE file,
    UINT64 session_id,
    UINT32 disk_handle);

AK_STATUS AkProtocolAdoptStagingAck(
    HANDLE file,
    UINT64 session_id,
    UINT32 disk_handle,
    LONG adopt_status,
    UINT32 adopted_count,
    UINT32 remaining_count,
    UINT32 attempt);

AK_STATUS AkProtocolCancelSlot(
    HANDLE file,
    UINT64 session_id,
    UINT32 disk_handle,
    UINT32 slot_type,
    UINT64 slot_id);

AK_STATUS AkProtocolPrepareReadBatch(
    AK_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT32 disk_handle,
    UINT64 tx_id,
    const YUMEDISK_READ_BATCH_ACK* acks,
    UINT32 ack_count,
    UINT32 slot_count,
    UINT32 group_id);

AK_STATUS AkProtocolFlushReadBatches(
    HANDLE file,
    UINT64 session_id,
    UINT32 disk_handle);

AK_STATUS AkProtocolPrepareWriteBatch(
    AK_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT32 disk_handle,
    UINT64 tx_id,
    UINT32 slot_count,
    UINT32 slot_capacity,
    UINT32 group_id,
    const YUMEDISK_WRITE_ACK_RANGE* ack_ranges,
    UINT32 ack_count);

AK_STATUS AkProtocolFlushWriteBatches(
    HANDLE file,
    UINT64 session_id,
    UINT32 disk_handle);

AK_STATUS AkProtocolPreparePostEventSlot(
    AK_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT32 disk_handle,
    UINT64 tx_id);
