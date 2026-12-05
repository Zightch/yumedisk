#pragma once

#include "common/internal.h"

AK_STATUS AkDiskCreate(
    AK_SESSION* session,
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops,
    void* disk_ctx,
    AK_DISK** out_disk);

AK_STATUS AkDiskRemove(
    AK_DISK* disk);

AK_STATUS AkDiskNotifyDataChanged(
    AK_DISK* disk);

/* 弹出路径：把 staging 接管结果回给驱动。0 表示接管成功；attempt 来自
   对应 StopPending 事件的 Flags，驱动只接受当前等待编号。 */
AK_STATUS AkDiskReportStagingAdopted(
    AK_DISK* disk,
    LONG status,
    UINT32 adopted_count,
    UINT32 remaining_count,
    UINT32 attempt);

AK_STATUS AkDiskQueryState(
    AK_DISK* disk,
    AK_DISK_STATE* out_state);

AK_STATUS AkDiskQueryStats(
    AK_DISK* disk,
    AK_DISK_STATS* out_stats);

AK_STATUS AkDiskQueryWaitState(
    AK_DISK* disk,
    AK_DISK_WAIT_STATE* out_state);

void AkDiskDestroyDetached(
    AK_DISK* disk);
