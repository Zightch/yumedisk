#include "disk/read/worker/worker.h"

#include "disk/read/batch/batch.h"
#include "disk/state/state.h"

/* 每个读 worker 交错使用这么多份批次上下文。发两份的设想是：一份在应用侧结算
   （拷贝载荷、组 ack）时，另一份已经在驱动里接着收新的读槽，媒体读不会因为拷贝
   而停摆；驱动侧按组内表头优先填批，所以同一组任意时刻只有一份在攒事件，另一份
   纯粹是槽池余量。实测（docs/progress/2026-10-17.md「单变量实验」）两份在 4K
   Q32/Q8/Q1 上一寸吞吐都没换来，反而把 rt_avg_us 从 37.5 抬到 85.2；只有 1M Q8
   快 9%（上一批 1MB 载荷还在驱动里拷贝时就能挂下一批槽）。因此定在 1：结构仍支持
   多份，需要时改这个常量即可。 */
#define AK_READ_BATCH_CONTEXT_COUNT 1u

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
    AK_READ_BATCH_CONTEXT batch_contexts[AK_READ_BATCH_CONTEXT_COUNT];
    /* 每份上下文自己的 ack：PayloadOffset 是相对该上下文输出缓冲的，上一批的
       ack 必须回到它自己的缓冲里去，不能串。 */
    YUMEDISK_READ_BATCH_ACK ack_records[AK_READ_BATCH_CONTEXT_COUNT][YUMEDISK_READ_BATCH_MAX_ACKS];
    UINT32 ack_counts[AK_READ_BATCH_CONTEXT_COUNT];
    HANDLE control_file;
    UINT64 session_id;
    AK_STATUS status;
    UINT32 batch_slot_count;
    UINT32 context_index;
    BOOLEAN shutting_down;
    BOOLEAN cancel_issued;
    UINT32 partial_flush_streak;
    /* 一个 worker 长时间只等到空批时逐步放长等待窗口：Q1 下大部分 worker 本来
       就没有读可收，按 10 ms 轮着醒来只会让它们不停去冲刷。一旦收回了事件就
       立即复位，活跃 worker 的等待窗口始终是最短的那个。 */
    DWORD wait_ms;
    UINT64 timing_start;

    worker = (AK_DISK_WORKER_CONTEXT*)context;
    if ((worker == NULL) || (worker->Disk == NULL)) {
        return 0u;
    }

    disk = worker->Disk;
    shutting_down = FALSE;
    cancel_issued = FALSE;
    (void)memset(ack_counts, 0, sizeof(ack_counts));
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

    for (context_index = 0u; context_index < AK_READ_BATCH_CONTEXT_COUNT; ++context_index) {
        status = AkDiskInitializeReadBatchContext(
            disk,
            &batch_contexts[context_index],
            batch_slot_count,
            worker->WorkerIndex + 1u);
        if (status != AK_STATUS_SUCCESS) {
            while (context_index != 0u) {
                context_index--;
                AkDiskDestroyReadBatchContext(&batch_contexts[context_index]);
            }
            AkDiskRecordCommandFailure(disk, status);
            AkDiskSetBroken(disk, status);
            return 0u;
        }
    }

    /* 常驻读 worker，每轮推进一次当前可见工作：每份上下文各自「投一批（上一批
       的 ack + 本批的槽）→ 完成就收割（逐笔把载荷写进输出缓冲、组装 ack）」，
       两份交错，所以一份在应用侧拷贝时另一份仍在驱动里收读槽。两个事件都没
       就绪才阻塞等待，等待超时就请微端口把未满批冲刷掉。 */
    for (;;) {
        DWORD wait_status;
        BOOLEAN drained;
        HANDLE wait_handles[AK_READ_BATCH_CONTEXT_COUNT];
        DWORD active_count;

        drained = FALSE;

        if (!shutting_down && AkDiskIsStopRequested(disk)) {
            shutting_down = TRUE;
        }

        if (!shutting_down) {
            for (context_index = 0u;
                 context_index < AK_READ_BATCH_CONTEXT_COUNT;
                 ++context_index) {
                AK_READ_BATCH_CONTEXT* batch_context;

                batch_context = &batch_contexts[context_index];
                if (batch_context->Active ||
                    !AkDiskIsRetryReady(batch_context->RetryTick)) {
                    continue;
                }

                timing_start = AkDiskTimerTicks();
                status = AkDiskIssueReadBatchAsync(
                    disk,
                    control_file,
                    session_id,
                    batch_context,
                    ack_records[context_index],
                    ack_counts[context_index]);
                AkDiskRecordReadSubmit(disk, AkDiskTimerDeltaNs(timing_start));
                if (status != AK_STATUS_SUCCESS) {
                    AkDiskRecordCommandFailure(disk, status);
                    AkDiskSetBroken(disk, status);
                    shutting_down = TRUE;
                    AkDiskReleaseReadSourceLeases(disk, batch_context);
                    ack_counts[context_index] = 0u;
                } else if (batch_context->Active) {
                    ack_counts[context_index] = 0u;
                }
            }
        }

        if (shutting_down && !cancel_issued) {
            /* 一批只取消一次：批身份就是这条命令的 TxId。 */
            for (context_index = 0u;
                 context_index < AK_READ_BATCH_CONTEXT_COUNT;
                 ++context_index) {
                if (batch_contexts[context_index].Active &&
                    (batch_contexts[context_index].BatchId != 0ull)) {
                    (void)AkProtocolCancelSlot(
                        control_file,
                        session_id,
                        disk->Params.TargetId,
                        YumeDiskSlotTypeRead,
                        batch_contexts[context_index].BatchId);
                }
            }
            cancel_issued = TRUE;
        }
        for (context_index = 0u;
             context_index < AK_READ_BATCH_CONTEXT_COUNT;
             ++context_index) {
            AK_READ_BATCH_CONTEXT* batch_context;
            UINT32 completed_ack_count;
            UINT32 completed_event_count;
            UINT32 completed_pending_count;
            UINT32 inflight_slot_count;
            BOOLEAN completed_idle;

            batch_context = &batch_contexts[context_index];
            if (!batch_context->Active ||
                (WaitForSingleObject(
                     batch_context->AsyncIo.Overlapped.hEvent,
                     0u) != WAIT_OBJECT_0)) {
                continue;
            }

            inflight_slot_count = batch_context->InflightSlotCount;
            completed_ack_count = 0u;
            completed_event_count = 0u;
            completed_pending_count = 0u;
            completed_idle = FALSE;
            timing_start = AkDiskTimerTicks();
            status = AkDiskHandleReadBatchCompletion(
                disk,
                control_file,
                batch_context,
                ack_records[context_index],
                &completed_ack_count,
                &completed_event_count,
                &completed_pending_count,
                &completed_idle);
            AkDiskRecordReadCompletion(disk, AkDiskTimerDeltaNs(timing_start));
            if (status != AK_STATUS_SUCCESS) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                shutting_down = TRUE;
                AkDiskReleaseReadSourceLeases(disk, batch_context);
                ack_counts[context_index] = 0u;
                continue;
            }

            AkDiskRecordReadQueueDepth(
                disk,
                completed_pending_count,
                disk->ReadBatchSlotCount);
            ack_counts[context_index] = completed_ack_count;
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
                            (LONG)batch_context->SlotCount,
                            completed_pending_count);
                    }
                }
            }
        }

        if (drained && !shutting_down) {
            continue;
        }

        active_count = 0u;
        for (context_index = 0u;
             context_index < AK_READ_BATCH_CONTEXT_COUNT;
             ++context_index) {
            if (batch_contexts[context_index].Active) {
                wait_handles[active_count] =
                    batch_contexts[context_index].AsyncIo.Overlapped.hEvent;
                active_count++;
            }
        }

        if (active_count == 0u) {
            /* 停机时没有在飞批次就是收尾了；否则两个上下文都在等复查重试。 */
            if (shutting_down) {
                break;
            }

            Sleep(wait_ms);
            continue;
        }

        wait_status = WaitForMultipleObjects(
            active_count,
            wait_handles,
            FALSE,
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

        if ((wait_status >= WAIT_OBJECT_0) &&
            (wait_status < (WAIT_OBJECT_0 + active_count))) {
            continue;
        }

        status = AkFromWin32Error(GetLastError());
        if (!shutting_down) {
            AkDiskRecordCommandFailure(disk, status);
            AkDiskSetBroken(disk, status);
            shutting_down = TRUE;
        }
    }

    for (context_index = 0u; context_index < AK_READ_BATCH_CONTEXT_COUNT; ++context_index) {
        AkDiskReleaseReadSourceLeases(disk, &batch_contexts[context_index]);
        AkDiskDestroyReadBatchContext(&batch_contexts[context_index]);
    }
    return 0u;
}
