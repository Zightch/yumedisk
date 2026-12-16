#pragma once

#include "../core/defs.h"

/* 直连控制命令处理器：自己校验头与载荷，调用方已通过端点/会话闸门。 */
NTSTATUS YdConfigureUnit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize);
/* 冷拔单元：直连 RemoveUnit 入口，先取 LifecycleMutex。 */
NTSTATUS YdUnitRemove(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize);
/* 撤端点并关闭事件通道；不拆单元（单元由 RemoveUnit/PnP/适配器停止收尾）。 */
NTSTATUS YdDetachControl(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize);
NTSTATUS YdStopResponse(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize);
NTSTATUS YdNotifyDataChanged(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize);
LONG YdControlSubmit(
    _In_ UINT64 MiniportContext,
    _In_ UINT64 CompletionContext,
    _In_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 Token,
    _In_ UINT64 CompletionRoutine);
