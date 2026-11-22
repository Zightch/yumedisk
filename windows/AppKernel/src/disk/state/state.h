#pragma once

#include "disk/internal.h"

DWORD AkDiskGetRetryTick(void);

UINT32 AkDiskCeilDivU32(
    UINT32 value,
    UINT32 divisor);

BOOLEAN AkDiskIsRetryReady(
    DWORD retry_tick);

BOOLEAN AkDiskIsStopRequested(
    const AK_DISK* disk);

BOOLEAN AkDiskIsRecoverableSlotStatus(
    AK_STATUS status);

BOOLEAN AkDiskIsRecoverableWriteAckStatus(
    AK_STATUS status);

BOOLEAN AkDiskIsRecoverableEventSlotStatus(
    AK_STATUS status);

UINT64 AkDiskTimerTicks(VOID);

UINT64 AkDiskTimerTicksPerSecond(VOID);

UINT64 AkDiskTimerDeltaNs(
    UINT64 start_ticks);

void AkDiskRecordReadCopy(
    AK_DISK* disk,
    UINT64 elapsed_ns);

void AkDiskRecordReadCompletion(
    AK_DISK* disk,
    UINT64 elapsed_ns);

void AkDiskRecordReadSubmit(
    AK_DISK* disk,
    UINT64 elapsed_ns);

void AkDiskRecordWriteSubmit(
    AK_DISK* disk,
    UINT64 elapsed_ns);

void AkDiskRecordWriteCompletion(
    AK_DISK* disk,
    UINT64 elapsed_ns);

void AkDiskRecordReadQueueDepth(
    AK_DISK* disk,
    UINT32 pending_count,
    LONG slot_count);

void AkDiskRecordReadSlotPost(
    AK_DISK* disk);

void AkDiskRecordReadSlotCompletion(
    AK_DISK* disk);

void AkDiskRecordWriteSlotPost(
    AK_DISK* disk);

void AkDiskRecordWriteSlotCompletion(
    AK_DISK* disk);

void AkDiskRecordWriteAckFlush(
    AK_DISK* disk,
    UINT32 range_count);

void AkDiskRecordWriteAckRangeFailures(
    AK_DISK* disk,
    UINT32 failure_count);

void AkDiskRecordFinalWriteCommitted(
    AK_DISK* disk);

void AkDiskRecordFinalWriteRejected(
    AK_DISK* disk);

void AkDiskRecordCommandFailure(
    AK_DISK* disk,
    AK_STATUS status);

void AkDiskRecordProtocolFailure(
    AK_DISK* disk,
    AK_STATUS status);

void AkDiskSetBroken(
    AK_DISK* disk,
    AK_STATUS status);

AK_STATUS AkDiskValidateParams(
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops);

void AkDiskInitializeState(
    AK_DISK* disk);

void AkDiskSetLastError(
    AK_DISK* disk,
    AK_STATUS status);

AK_STATUS AkDiskPrepareNotifyDataChanged(
    AK_DISK* disk,
    AK_SESSION** out_session,
    UINT32* out_target_id);
