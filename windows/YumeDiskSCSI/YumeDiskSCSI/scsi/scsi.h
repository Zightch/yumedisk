#pragma once

#include "..\queue\queue.h"

/* Handles one SCSI CDB. Returns TRUE when the read or write queue took the SRB
   over: that SRB is then pending and the caller must not complete it, because
   the queue completes it when the acks for its fragments arrive. Returns FALSE
   when the SRB already carries its final status. The caller must decide from
   this result and not from SrbStatus, which the queue may rewrite the moment
   the SRB is queued. */
BOOLEAN
DiskHandleScsiCdb(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UCHAR TargetId,
    _Inout_ UCHAR* SrbStatus,
    _Inout_ UCHAR* ScsiStatus,
    _Inout_updates_bytes_(*DataTransferLength) PUCHAR DataBuffer,
    _Inout_ ULONG* DataTransferLength,
    _Inout_updates_bytes_opt_(*SenseInfoBufferLength) PUCHAR SenseInfoBuffer,
    _Inout_ UCHAR* SenseInfoBufferLength,
    _In_ PCDB Cdb
);
