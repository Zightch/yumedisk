#pragma once

#include "common/internal.h"

typedef struct AK_MESSAGE_BUFFER {
    PYUMEDISK_MESSAGE Message;
    DWORD Size;
} AK_MESSAGE_BUFFER;

typedef struct AK_ASYNC_IO {
    OVERLAPPED Overlapped;
    BOOLEAN Active;
} AK_ASYNC_IO;

AK_STATUS AkProtocolMessageAllocate(
    ULONG payload_capacity,
    AK_MESSAGE_BUFFER* out_buffer);

void AkProtocolMessageRelease(
    AK_MESSAGE_BUFFER* buffer);

AK_STATUS AkProtocolAsyncIoInitialize(
    AK_ASYNC_IO* async_io);

void AkProtocolAsyncIoDestroy(
    AK_ASYNC_IO* async_io);

AK_STATUS AkProtocolAsyncIoBegin(
    HANDLE file,
    const AK_MESSAGE_BUFFER* request,
    void* output_buffer,
    DWORD output_buffer_size,
    AK_ASYNC_IO* async_io);

AK_STATUS AkProtocolAsyncIoFinish(
    HANDLE file,
    AK_ASYNC_IO* async_io,
    DWORD* out_bytes_transferred);

/* The owner must still call Finish exactly once after a successful Begin. */
void AkProtocolAsyncIoCancel(
    HANDLE file,
    AK_ASYNC_IO* async_io);

/* 短命令原地收发。只传输本条命令的正文，查询另留响应空间。 */
typedef union AK_SHORT_COMMAND {
    struct {
        YUMEDISK_HEADER Header;
        union {
            YUMEDISK_CREATE_DISK Create;
            YUMEDISK_KMDF_INFO Info;
            YUMEDISK_REMOVE_DISK Remove;
            YUMEDISK_STOP_RESPONSE Stop;
            YUMEDISK_CANCEL_SLOT Cancel;
        } Payload;
    };
    YUMEDISK_MESSAGE Message;
} AK_SHORT_COMMAND;

AK_STATUS AkProtocolValidateReply(const YUMEDISK_HEADER* request,
    const YUMEDISK_HEADER* reply, DWORD capacity, DWORD returned);
AK_STATUS AkProtocolSendShortCommand(HANDLE file, AK_SHORT_COMMAND* command);

/* 零槽冲刷原地返回结果，Closed 从结果头读取。 */
typedef union AK_WRITE_FLUSH {
    BYTE Storage[sizeof(YUMEDISK_HEADER) + sizeof(YUMEDISK_WRITE_BATCH_RESULT)];
    YUMEDISK_MESSAGE Message;
    YUMEDISK_WRITE_BATCH_RESULT Result;
} AK_WRITE_FLUSH;

AK_STATUS AkProtocolFlushWriteBatches(
    HANDLE file, UINT64 session_id, UINT32 disk_handle, AK_WRITE_FLUSH* flush);

AK_STATUS AkProtocolOpenControlDevice(
    HANDLE* out_file);

AK_STATUS AkProtocolQueryKmdfInfo(
    HANDLE file,
    YUMEDISK_KMDF_INFO* out_info,
    UINT64* out_session_id);

AK_STATUS AkProtocolSendHeartbeat(
    HANDLE file,
    UINT64 session_id);

AK_STATUS AkProtocolSweep(HANDLE file, UINT64 session_id, YUMEDISK_COMMAND kind);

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

AK_STATUS AkProtocolStopResponse(
    HANDLE file,
    UINT64 session_id,
    UINT32 disk_handle,
    LONG status_value,
    UINT32 attempt);

void AkProtocolCancelBatch(
    HANDLE file,
    AK_ASYNC_IO* async_io,
    const AK_MESSAGE_BUFFER* request);

/* 每个 worker 的请求按最大 ACK 数分配。上次 I/O 完成后，直接在尾部构造下批 ACK。 */
static inline YUMEDISK_READ_BATCH_ACK* AkProtocolReadAcks(AK_MESSAGE_BUFFER* request)
{
    return (YUMEDISK_READ_BATCH_ACK*)(request->Message->Payload + YUMEDISK_READ_BATCH_BASE_SIZE);
}

static inline YUMEDISK_WRITE_ACK_RANGE* AkProtocolWriteAcks(AK_MESSAGE_BUFFER* request)
{
    return (YUMEDISK_WRITE_ACK_RANGE*)(request->Message->Payload + YUMEDISK_WRITE_BATCH_BASE_SIZE);
}

AK_STATUS AkProtocolPrepareReadBatch(
    AK_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT32 disk_handle,
    UINT64 tx_id,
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
    UINT32 ack_count);

AK_STATUS AkProtocolPreparePostEventSlot(
    AK_MESSAGE_BUFFER* request,
    UINT64 session_id,
    UINT64 tx_id);
