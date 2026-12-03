#include "disk/read/worker/worker.h"

#include "disk/read/batch/batch.h"
#include "disk/state/state.h"

/* 每个读 worker 固定一份批次上下文。发两份的设想是：一份在应用侧结算
   （拷贝载荷、组 ack）时，另一份已经在驱动里接着收新的读槽，媒体读不会因为拷贝
   而停摆；实测（docs/progress/2026-10-17.md「单变量实验」）两份在 4K Q32/Q8/Q1
   上一寸吞吐都没换来，反而把 rt_avg_us 从 37.5 抬到 85.2，只有 1M Q8 快 9%。
   因此只保留一份：投一批（上一批的 ack + 本批的槽）→ 完成就收割（逐笔把载荷写
   进输出缓冲、组装 ack）。 */

UINT32 AkDiskComputeReadWorkerSlotCount(
    const AK_DISK* disk,
    UINT32 worker_index)
{
    UINT32 worker_count;
    UINT32 base_count;
    UINT32 remainder;

    worker_count = (UINT32)disk->Params.ReadWorkerCount;
    if (worker_count == 0u) {
        return 0u;
    }

    base_count = disk->Params.QueueDepth / worker_count;
    remainder = disk->Params.QueueDepth % worker_count;
    if (worker_index < remainder) {
        base_count += 1u;
    }

    return base_count;
}
DWORD WINAPI AkDiskReadWorkerThreadProc(
    LPVOID context)
{
    AK_DISK_WORKER_CONTEXT* worker;
    AK_DISK* disk;
    AK_READ_BATCH_CONTEXT batch_context;
    YUMEDISK_READ_BATCH_ACK ack_records[YUMEDISK_READ_BATCH_MAX_ACKS];
    UINT32 ack_count;
    HANDLE control_file;
    UINT64 session_id;
    AK_STATUS status;
    UINT32 batch_slot_count;
    BOOLEAN shutting_down;
    BOOLEAN cancel_issued;
    UINT32 partial_flush_streak;
    /* 一个 worker 长时间只等到空批时逐步放长等待窗口：Q1 下大部分 worker 本来
       就没有读可收，按 10 ms 轮着醒来只会让它们不停去冲刷。一旦收回了事件就
       立即复位，活跃 worker 的等待窗口始终是最短的那个。 */
    DWORD wait_ms;

    worker = (AK_DISK_WORKER_CONTEXT*)context;
    if ((worker == NULL) || (worker->Disk == NULL)) {
        return 0u;
    }

    disk = worker->Disk;
    shutting_down = FALSE;
    cancel_issued = FALSE;
    ack_count = 0u;
    partial_flush_streak = 0u;
    wait_ms = AK_DISK_SLOT_ENGINE_POLL_MS;

    status = AkSessionAcquireTransport(disk->Session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        AkDiskSetBroken(disk, status);
        return 0u;
    }

    batch_slot_count = (UINT32)disk->ReadBatchSlotCount;
    if (batch_slot_count == 0u) {
        batch_slot_count = 1u;
    }
    if (batch_slot_count > (UINT32)YUMEDISK_READ_BATCH_MAX_SLOTS) {
        batch_slot_count = (UINT32)YUMEDISK_READ_BATCH_MAX_SLOTS;
    }

    status = AkDiskInitializeReadBatchContext(
        disk,
        &batch_context,
        batch_slot_count,
        worker->WorkerIndex + 1u);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        AkDiskSetBroken(disk, status);
        return 0u;
    }

    /* 常驻读 worker，每轮推进一次当前可见工作：投一批（上一批的 ack + 本批的
       槽）→ 完成就收割（逐笔把载荷写进输出缓冲、组装 ack）。事件没就绪才阻塞
       等待，等待超时就请微端口把未满批冲刷掉。 */
    for (;;) {
        DWORD wait_status;
        BOOLEAN drained;

        drained = FALSE;

        if (!shutting_down && AkDiskIsStopRequested(disk)) {
            shutting_down = TRUE;
        }

        if (!shutting_down &&
            !batch_context.Active &&
            AkDiskIsRetryReady(batch_context.RetryTick)) {
            status = AkDiskIssueReadBatchAsync(
                disk,
                control_file,
                session_id,
                &batch_context,
                ack_records,
                ack_count);
            if (status != AK_STATUS_SUCCESS) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                shutting_down = TRUE;
                AkDiskReleaseReadSourceLeases(disk, &batch_context);
                ack_count = 0u;
            } else if (batch_context.Active) {
                ack_count = 0u;
            }
        }

        if (shutting_down && !cancel_issued) {
            /* 先做 OS 级取消：它不依赖驱动响应，能保证在飞 IOCTL 以 aborted
               完成并 signal hEvent，等待才不会永久空等。控制句柄失效时
               CancelIoEx 可能不送达，交给 AkDiskStopWorkersBounded 的 5 秒
               预算兜底。 */
            if (batch_context.Active) {
                (void)AkProtocolAsyncIoCancel(
                    control_file,
                    &batch_context.AsyncIo);
            }

            /* 再请驱动侧把批槽收回去：一批只取消一次，批身份就是这条命令的
               TxId。驱动没收掉也不影响 worker 退出，OS 取消已经把 IO 完成掉。 */
            if (batch_context.Active &&
                (batch_context.BatchId != 0ull)) {
                (void)AkProtocolCancelSlot(
                    control_file,
                    session_id,
                    disk->Params.TargetId,
                    YumeDiskSlotTypeRead,
                    batch_context.BatchId);
            }
            cancel_issued = TRUE;
        }

        if (batch_context.Active &&
            (WaitForSingleObject(
                 batch_context.AsyncIo.Overlapped.hEvent,
                 0u) == WAIT_OBJECT_0)) {
            UINT32 completed_ack_count;
            UINT32 completed_event_count;
            UINT32 completed_pending_count;
            UINT32 inflight_slot_count;
            BOOLEAN completed_idle;

            inflight_slot_count = batch_context.InflightSlotCount;
            completed_ack_count = 0u;
            completed_event_count = 0u;
            completed_pending_count = 0u;
            completed_idle = FALSE;
            status = AkDiskHandleReadBatchCompletion(
                disk,
                control_file,
                &batch_context,
                ack_records,
                &completed_ack_count,
                &completed_event_count,
                &completed_pending_count,
                &completed_idle);
            if (status != AK_STATUS_SUCCESS) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                shutting_down = TRUE;
                AkDiskReleaseReadSourceLeases(disk, &batch_context);
                ack_count = 0u;
            } else {
                ack_count = completed_ack_count;
                drained = TRUE;

                if (completed_event_count != 0u) {
                    wait_ms = AK_DISK_SLOT_ENGINE_POLL_MS;

                    if (completed_event_count < inflight_slot_count) {
                        /* 没满就回来了：这是冲刷的结果。连续几次都攒不满才收缩，
                           躲开启动/换挡瞬间的少量在飞请求，别把批永久压到 1。
                           驱动在队列见底时主动收的批不算：它只说明此刻恰好没有
                           更多读，不说明批比真实并发大。 */
                        if (!completed_idle) {
                            partial_flush_streak += 1u;
                            if (partial_flush_streak >= 3u) {
                                AkDiskShrinkReadBatchSlots(disk, completed_event_count);
                            }
                        }
                    } else {
                        partial_flush_streak = 0u;
                        /* 「填满」本身不证明还有并发：1 格批在任何负载下都会
                           被填满。驱动在完成批时报告了当时还在排队的读；只有排队
                           的读够再填满一整批，才说明批大小确实小于 offered depth。
                           只要求「非零」会让 Q32 在 8 和 9～24 之间来回：加到 9
                           就凑不满、超时冲刷、再缩回 8，avgbatch 被拖到 6 以下。 */
                        if (completed_pending_count >= inflight_slot_count) {
                            AkDiskGrowReadBatchSlots(
                                disk,
                                (LONG)batch_context.SlotCount,
                                completed_pending_count);
                        }
                    }
                }
            }
        }

        if (drained && !shutting_down) {
            continue;
        }

        if (!batch_context.Active) {
            /* 停机时没有在飞批次就是收尾了；否则上下文在等复查重试。 */
            if (shutting_down) {
                break;
            }

            Sleep(wait_ms);
            continue;
        }

        wait_status = WaitForSingleObject(
            batch_context.AsyncIo.Overlapped.hEvent,
            wait_ms);
        if (wait_status == WAIT_TIMEOUT) {

            if (!shutting_down) {
                /* 这批在窗口里没攒满，别的 worker 的批也可能一样。冲刷一次就完成
                   该 target 上所有未满批；下一轮每个 worker 都会带着
                   RESULT.EventCount 回来。一个窗口里只发一条：被别的 worker
                   抢先发过就直接接着等，自己的批会随那次冲刷一起回来。 */
                if (AkDiskTryClaimReadFlush(disk)) {
                    status = AkProtocolFlushReadBatches(
                        control_file,
                        session_id,
                        disk->Params.TargetId);
                    if (status != AK_STATUS_SUCCESS &&
                        !AkDiskIsStopRequested(disk)) {
                        AkDiskRecordCommandFailure(disk, status);
                    }
                }
            }

            if (wait_ms < AK_DISK_SLOT_ENGINE_IDLE_POLL_MAX_MS) {
                wait_ms *= 2u;
                if (wait_ms > AK_DISK_SLOT_ENGINE_IDLE_POLL_MAX_MS) {
                    wait_ms = AK_DISK_SLOT_ENGINE_IDLE_POLL_MAX_MS;
                }
            }
            continue;
        }

        if (wait_status == WAIT_OBJECT_0) {
            continue;
        }

        status = AkFromWin32Error(GetLastError());
        if (!shutting_down) {
            AkDiskRecordCommandFailure(disk, status);
            AkDiskSetBroken(disk, status);
            shutting_down = TRUE;
        }
    }

    AkDiskReleaseReadSourceLeases(disk, &batch_context);
    AkDiskDestroyReadBatchContext(&batch_context);
    return 0u;
}
