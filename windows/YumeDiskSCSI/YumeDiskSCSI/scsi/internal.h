#pragma once

#include "scsi.h"

#include <ntddscsi.h>

UINT32 DiskReadBigEndian32(
    _In_reads_(4) const UCHAR* Bytes
);

UINT64 DiskReadBigEndian64(
    _In_reads_(8) const UCHAR* Bytes
);

BOOLEAN DiskTryParseReadWriteCdb(
    _In_ const YUME_DISK* Disk,
    _In_ PCDB Cdb,
    _In_ ULONG TransferLength,
    _Out_ UINT64* Lba,
    _Out_ ULONG* BlockCount
);

UCHAR DiskMapQueueFailureToSrbStatus(
    _In_ NTSTATUS Status
);

VOID DiskFillWriteProtectedSense(
    _Inout_updates_bytes_opt_(*SenseInfoBufferLength) PUCHAR SenseInfoBuffer,
    _Inout_ UCHAR* SenseInfoBufferLength
);

VOID DiskFillIllegalRequestSense(
    _Inout_updates_bytes_opt_(*SenseInfoBufferLength) PUCHAR SenseInfoBuffer,
    _Inout_ UCHAR* SenseInfoBufferLength
);

VOID DiskFillAbortedCommandSense(
    _Inout_updates_bytes_opt_(*SenseInfoBufferLength) PUCHAR SenseInfoBuffer,
    _Inout_ UCHAR* SenseInfoBufferLength
);

BOOLEAN DiskModeSelectRequestsWriteCache(
    _In_opt_ PUCHAR DataBuffer,
    _In_ ULONG Length,
    _In_ ULONG HeaderLength
);

VOID DiskFillUnitAttentionSenseDataChanged(
    _Inout_updates_bytes_opt_(*SenseInfoBufferLength) PUCHAR SenseInfoBuffer,
    _Inout_ UCHAR* SenseInfoBufferLength
);

BOOLEAN DiskTryReturnPendingDataChangedUa(
    _Inout_ PYUME_DISK Disk,
    _In_ UCHAR TargetId,
    _In_ UCHAR Opcode,
    _In_ const char* Path,
    _Inout_ UCHAR* SrbStatus,
    _Inout_ UCHAR* ScsiStatus,
    _Inout_ ULONG* DataTransferLength,
    _Inout_updates_bytes_opt_(*SenseInfoBufferLength) PUCHAR SenseInfoBuffer,
    _Inout_ UCHAR* SenseInfoBufferLength
);

VOID DiskHandleReportLuns(
    _Inout_updates_bytes_(TransferLength) PUCHAR DataBuffer,
    _In_ ULONG TransferLength,
    _Out_ ULONG* DataTransferLength,
    _Out_ UCHAR* SrbStatus
);

VOID DiskHandleInquiry(
    _Inout_updates_bytes_(TransferLength) PUCHAR DataBuffer,
    _In_ ULONG TransferLength,
    _In_ PCDB Cdb,
    _Out_ ULONG* DataTransferLength,
    _Out_ UCHAR* SrbStatus
);

VOID DiskHandleReadCapacity10(
    _In_ PYUME_DISK Disk,
    _Inout_updates_bytes_(TransferLength) PUCHAR DataBuffer,
    _In_ ULONG TransferLength,
    _Out_ ULONG* DataTransferLength,
    _Out_ UCHAR* SrbStatus
);

VOID DiskHandleReadCapacity16(
    _In_ PYUME_DISK Disk,
    _In_ PCDB Cdb,
    _Inout_updates_bytes_(TransferLength) PUCHAR DataBuffer,
    _In_ ULONG TransferLength,
    _Out_ ULONG* DataTransferLength,
    _Out_ UCHAR* SrbStatus
);

VOID DiskHandleRequestSense(
    _Inout_ PYUME_DISK Disk,
    _In_ UCHAR TargetId,
    _Inout_updates_bytes_(TransferLength) PUCHAR DataBuffer,
    _In_ ULONG TransferLength,
    _Out_ ULONG* DataTransferLength
);

VOID DiskHandleModeSense(
    _In_ UCHAR PageCode,
    _Inout_updates_bytes_(RequiredLength) PUCHAR DataBuffer,
    _In_ ULONG TransferLength,
    _In_ ULONG HeaderLength,
    _In_ UCHAR DeviceSpecificParameterIndex,
    _In_ BOOLEAN ReadOnly,
    _Out_ ULONG* DataTransferLength,
    _Out_ UCHAR* SrbStatus
);
