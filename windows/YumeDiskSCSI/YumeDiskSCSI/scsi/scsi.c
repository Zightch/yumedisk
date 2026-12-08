/*++
    scsi/scsi.c - SRB 入口分类与 CDB 地址 / ExData 校验。

    分类表见 2026-12-07-driver-protocol-contract.md §8.1。
    HwStartIo 不等待：每笔 SRB 要么就地完成，要么交给队列 / worker。
--*/

#include "../core/defs.h"

static
BOOLEAN
YdHandleExecuteScsi(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    PSRBEX_DATA_SCSI_CDB16 exData;
    ULONG targetId;

    exData = (PSRBEX_DATA_SCSI_CDB16)YdSrbGetScsiExData(Srb, SrbExDataTypeScsiCdb16);
    if (exData == NULL) {
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST);
        return TRUE;
    }
    if (exData->Length < SRBEX_DATA_SCSI_CDB16_LENGTH) {
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST);
        return TRUE;
    }
    if ((exData->CdbLength == 0) || (exData->CdbLength > 16)) {
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_PARAMETER);
        return TRUE;
    }

    if (!YdSrbGetAddress(Srb, &targetId)) {
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_PARAMETER);
        return TRUE;
    }

    /* YdHandleCdb 返回 TRUE 表示"状态已经设好、但还没完成"，由这里统一完成；
       返回 FALSE 表示所有权已交出（队列 / 媒体 worker / flush 作业），
       或者函数内部已经完成过，这里不能碰。 */
    if (YdHandleCdb(&Adapter->Targets[targetId], Srb, exData->Cdb, exData->CdbLength)) {
        YdSrbNotifyComplete(Adapter, Srb);
    }
    return TRUE;
}

static
BOOLEAN
YdHandleFlush(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    YD_FLUSH_JOB *job = YdFlushJobAllocate(Adapter);

    if (job == NULL) {
        YdSrbComplete(Adapter, Srb, STATUS_INSUFFICIENT_RESOURCES);
        return TRUE;
    }

    RtlZeroMemory(job, sizeof(*job));
    job->Kind = YdFlushKindFlush;
    job->TargetId = YD_ALL_TARGETS;
    job->Srb = Srb;
    RtlFillMemory(job->Targets, sizeof(job->Targets), 0xFF);

    (VOID)YdFlushSubmit(Adapter, job);
    return TRUE;
}

static
BOOLEAN
YdHandleResetSrb(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ BOOLEAN BusWide)
{
    ULONG set[8];
    ULONG targetId;

    RtlZeroMemory(set, sizeof(set));

    if (BusWide) {
        RtlFillMemory(set, sizeof(set), 0xFF);
    } else {
        /* 地址缺失或非法不等于 target 0，也不是总线 reset。 */
        if (!YdSrbGetAddress(Srb, &targetId)) {
            YdSrbComplete(Adapter, Srb, STATUS_INVALID_PARAMETER);
            return TRUE;
        }
        set[targetId / 32] |= (1UL << (targetId % 32));
    }

    (VOID)YdResetTargets(Adapter, set, Srb);
    return TRUE;
}

static
BOOLEAN
YdHandlePnp(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    PSRBEX_DATA_PNP pnp = (PSRBEX_DATA_PNP)YdSrbGetScsiExData(Srb, SrbExDataTypePnP);
    STOR_PNP_ACTION action;
    ULONG flags;
    ULONG targetId = 0;
    BOOLEAN unitRequest;

    YD_TRACE_ON("PNP:enter");

    if (pnp == NULL) {
        YD_TRACE_ARG2("PNP:no-exdata", Srb->NumSrbExData, Srb->SrbLength);
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST);
        return TRUE;
    }
    if (pnp->Length < SRBEX_DATA_PNP_LENGTH) {
        YD_TRACE_ARG("PNP:bad-len", pnp->Length);
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST);
        return TRUE;
    }

    action = pnp->PnPAction;
    flags = pnp->SrbPnPFlags;
    unitRequest = ((flags & SRB_PNP_FLAGS_ADAPTER_REQUEST) == 0);

    if (unitRequest && !YdSrbGetAddress(Srb, &targetId)) {
        YD_TRACE_ARG2("PNP:bad-addr", action, flags);
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_PARAMETER);
        return TRUE;
    }

    (VOID)YdAdapterPnp(Adapter, Srb, unitRequest, targetId);
    YD_TRACE_ARG2("PNP:ret", action, SrbGetSrbStatus(Srb));
    return TRUE;
}

BOOLEAN
YdScsiStartIo(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    ULONG function;

    if (Srb->Function != SRB_FUNCTION_STORAGE_REQUEST_BLOCK) {
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST);
        return TRUE;
    }

    function = SrbGetSrbFunction(Srb);

    switch (function) {
    case SRB_FUNCTION_EXECUTE_SCSI:
        return YdHandleExecuteScsi(Adapter, Srb);

    case SRB_FUNCTION_IO_CONTROL:
        (VOID)YdControlIoctl(Adapter, Srb);
        return TRUE;

    case SRB_FUNCTION_PNP:
        return YdHandlePnp(Adapter, Srb);

    case SRB_FUNCTION_FLUSH:
        return YdHandleFlush(Adapter, Srb);

    case SRB_FUNCTION_ABORT_COMMAND:
    case SRB_FUNCTION_RESET_DEVICE:
    case SRB_FUNCTION_RESET_LOGICAL_UNIT:
        return YdHandleResetSrb(Adapter, Srb, FALSE);

    case SRB_FUNCTION_RESET_BUS:
        return YdHandleResetSrb(Adapter, Srb, TRUE);

    default:
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST);
        return TRUE;
    }
}
