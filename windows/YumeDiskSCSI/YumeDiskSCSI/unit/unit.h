#pragma once

#include "../core/defs.h"

VOID YdUnitInit(_Inout_ YD_UNIT *Unit, _Inout_ YD_ADAPTER *Adapter);
VOID YdUnitGetGeometry(_In_ YD_UNIT *Unit, _Out_ YD_GEOMETRY *Geometry);
BOOLEAN YdUnitConsumeUa(_Inout_ YD_UNIT *Unit);
BOOLEAN YdUnitIsPresent(_In_ YD_UNIT *Unit);
BOOLEAN YdUnitEjectPending(_In_ YD_UNIT *Unit);
BOOLEAN YdUnitAbortRequested(_In_ YD_UNIT *Unit);
VOID YdUnitSignalProgress(_In_ YD_UNIT *Unit);

NTSTATUS YdUnitConfigure(_Inout_ YD_ADAPTER *Adapter,
                         _In_ const YUMEDISK_CONFIGURE_UNIT *Configure);
BOOLEAN YdUnitFinishPrepare(_Inout_ YD_UNIT *Unit, _In_ NTSTATUS Status);

/* HwInitialize（PASSIVE）创建常驻 PrepareReady worker；失败让适配器启动失败。 */
NTSTATUS YdPrepareStart(_Inout_ YD_ADAPTER *Adapter);
/* ConfigureUnit 返回后请求 PrepareReady；只置位唤醒 worker，不阻塞。 */
NTSTATUS YdUnitRequestPrepare(_Inout_ YD_ADAPTER *Adapter);
/* 适配器停止：置停止标志、唤醒 worker 并等它退出。PASSIVE。 */
VOID YdPrepareStop(_Inout_ YD_ADAPTER *Adapter);
/* PnP 移除先等 PrepareReady 结果或适配器停止，再拆除。PASSIVE。 */
VOID YdUnitRemoveForPnp(_Inout_ YD_UNIT *Unit);
/* 自己取 LifecycleMutex 后拆除；PnP 与适配器停止用这个入口。 */
VOID YdUnitTearDown(_Inout_ YD_UNIT *Unit, _In_ BOOLEAN NotifyBusChange);
VOID YdUnitEjectFinish(
    _Inout_ YD_UNIT *Unit,
    _In_ const YD_FLUSH_JOB *Job,
    _In_ YD_COMPLETION Reply,
    _In_ NTSTATUS Status);

BOOLEAN YdUnitBeginEject(_Inout_ YD_UNIT *Unit, _Inout_ PSTORAGE_REQUEST_BLOCK Srb);
NTSTATUS YdUnitWatchSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ YD_COMPLETION Completion);
