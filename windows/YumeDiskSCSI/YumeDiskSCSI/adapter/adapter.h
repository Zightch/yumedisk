#pragma once

#include "../core/defs.h"

NTSTATUS YdAdapterStart(_Inout_ YD_ADAPTER *Adapter, _In_ PVOID StorPortHandle);
VOID YdAdapterStop(_Inout_ YD_ADAPTER *Adapter);
VOID YdAdapterBusChange(_Inout_ YD_ADAPTER *Adapter);
/* 启动结果反向上报给总线：HwInitialize 末尾调用一次（成功或失败）。 */
NTSTATUS YdReportAdapterState(_Inout_ YD_ADAPTER *Adapter, _In_ NTSTATUS Status);
BOOLEAN YdAdapterPnp(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb);
SCSI_UNIT_CONTROL_STATUS YdAdapterUnitControl(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ SCSI_UNIT_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters);
SCSI_ADAPTER_CONTROL_STATUS YdAdapterAdapterControl(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ SCSI_ADAPTER_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters);
