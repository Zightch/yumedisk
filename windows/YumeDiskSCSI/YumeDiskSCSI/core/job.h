#pragma once

#include "..\core\defs.h"

/* 建删盘作业槽。每 adapter 一个 PASSIVE worker，串行执行生命周期作业；
   提交方排在后面等自己作业的完成事件，不再返回 STATUS_DEVICE_BUSY。

   队列和 worker 由 DiskInitializeJobWorker 在 DiskInitializeAdapter 里创建，
   DiskShutdownJobWorker 在 DiskFreeAdapterResources 里停止。 */

VOID
DiskInitializeJobWorker(
    _In_ PDEVICE_CONTEXT Extension
);

VOID
DiskShutdownJobWorker(
    _In_ PDEVICE_CONTEXT Extension
);

/* 入队，不等待。返回 STATUS_PENDING 表示作业归 worker：SRB 作业由 worker
   在完成后 RequestComplete 并释放；非 SRB 作业由调用方自己等 Done。队列满、
   worker 未启动、正在卸载返回对应的 NTSTATUS，作业没有执行、归调用方释放。 */
NTSTATUS
DiskSubmitJob(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUME_JOB Job
);

/* 提交一次系统移除（HwUnitControl 用；它是同步回调，不能返回 BUSY 让端口
   驱动重试）。Done 非空：调用方等这个事件，醒来后读作业 Status 并
   DiskFree(OutJob)。返回 STATUS_PENDING 表示已入队；其它返回值表示没有
   入队，作业已释放。 */
NTSTATUS
DiskSubmitSystemRemove(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ UINT32 TargetId,
    _In_ PKEVENT Done,
    _Out_opt_ PYUME_JOB* OutJob
);

/* 系统移除的实际结算：完成在途 I/O、交付 TargetRemoved，不改 target 状态。
   PnP SRB 在不忙时就地调用它。 */
VOID
DiskSettleSystemRemove(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ UINT32 TargetId
);

/* 这个 target 上有没有排着或正在跑的生命周期作业。PnP 移除用它决定是就地
   结算还是返回 SRB_STATUS_BUSY 让端口驱动重试。 */
BOOLEAN
DiskJobSlotBusy(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ UINT32 TargetId
);
