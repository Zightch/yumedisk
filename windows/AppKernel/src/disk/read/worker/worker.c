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
    /* 临时测量累加器：读路径分层计时用，见 docs/tmp/todo-memory-disk-io-latency.md。 */
    UINT64 probe_loop_start;
    UINT64 probe_issue_ticks;
    UINT64 probe_build_ticks;
    UINT64 probe_submit_ticks;
    UINT64 probe_drain_ticks;
    UINT64 probe_wait_ticks;
    UINT64 probe_wait_event_ticks;
    UINT64 probe_roundtrip_ticks;
    UINT32 probe_served;
    UINT32 probe_served_fast;
    UINT32 probe_served_slow;
    UINT32 probe_drain_calls;
    UINT32 probe_batches;
    UINT32 probe_max_batch;
    UINT32 probe_wait_timeouts;
    UINT32 probe_flushes;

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
    probe_loop_start = 0ull;
    probe_issue_ticks = 0ull;
    probe_build_ticks = 0ull;
    probe_submit_ticks = 0ull;
    probe_drain_ticks = 0ull;
    probe_wait_ticks = 0ull;
    probe_wait_event_ticks = 0ull;
    probe_roundtrip_ticks = 0ull;
    probe_served = 0u;
    probe_served_fast = 0u;
    probe_served_slow = 0u;
    probe_drain_calls = 0u;
    probe_batches = 0u;
    probe_max_batch = 0u;
    probe_wait_timeouts = 0u;
    probe_flushes = 0u;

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
        UINT64 probe_block_start;
        HANDLE wait_handles[AK_READ_BATCH_CONTEXT_COUNT];
        DWORD active_count;

        drained = FALSE;

        if (probe_loop_start == 0ull) {
            probe_loop_start = AkDiskProbeTicks();
        }

        probe_block_start = AkDiskProbeTicks();
        if (!shutting_down && AkDiskIsStopRequested(disk)) {
            shutting_down = TRUE;
        }

        if (!shutting_down) {
            for (context_index = 0u;
                 context_index < AK_READ_BATCH_CONTEXT_COUNT;
                 ++context_index) {
                AK_READ_BATCH_CONTEXT* batch_context;
                UINT64 build_ticks;
                UINT64 submit_ticks;

                batch_context = &batch_contexts[context_index];
                if (batch_context->Active ||
                    !AkDiskIsRetryReady(batch_context->RetryTick)) {
                    continue;
                }

                status = AkDiskIssueReadBatchAsync(
                    disk,
                    control_file,
                    session_id,
                    batch_context,
                    ack_records[context_index],
                    ack_counts[context_index],
                    &build_ticks,
                    &submit_ticks);
                if (status != AK_STATUS_SUCCESS) {
                    AkDiskRecordCommandFailure(disk, status);
                    AkDiskSetBroken(disk, status);
                    shutting_down = TRUE;
                    AkDiskReleaseReadSourceLeases(disk, batch_context);
                    ack_counts[context_index] = 0u;
                } else if (batch_context->Active) {
                    ack_counts[context_index] = 0u;
                    probe_build_ticks += build_ticks;
                    probe_submit_ticks += submit_ticks;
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
        probe_issue_ticks += AkDiskProbeTicks() - probe_block_start;

        probe_block_start = AkDiskProbeTicks();
        for (context_index = 0u;
             context_index < AK_READ_BATCH_CONTEXT_COUNT;
             ++context_index) {
            AK_READ_BATCH_CONTEXT* batch_context;
            UINT32 completed_ack_count;
            UINT32 completed_event_count;
            UINT32 completed_pending_count;
            UINT32 inflight_slot_count;
            BOOLEAN completed_idle;
            UINT64 probe_delta;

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
            status = AkDiskHandleReadBatchCompletion(
                disk,
                control_file,
                batch_context,
                ack_records[context_index],
                &completed_ack_count,
                &completed_event_count,
                &completed_pending_count,
                &completed_idle);
            if (status != AK_STATUS_SUCCESS) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                shutting_down = TRUE;
                AkDiskReleaseReadSourceLeases(disk, batch_context);
                ack_counts[context_index] = 0u;
                continue;
            }

            ack_counts[context_index] = completed_ack_count;
            drained = TRUE;

            probe_delta = 0ull;
            if (batch_context->PostTick != 0ull) {
                probe_delta = AkDiskProbeTicks() - batch_context->PostTick;
                batch_context->PostTick = 0ull;
            }

            if (completed_event_count != 0u) {
                wait_ms = AK_DISK_SLOT_ENGINE_POLL_MS;
                probe_served += completed_event_count;
                probe_batches += 1u;
                if (completed_event_count > probe_max_batch) {
                    probe_max_batch = completed_event_count;
                }

                /* 投批到完成的区间里，批在驱动侧空等的部分单独计，不混进
                   平摊到每笔读的往返均值。 */
                if (probe_delta <
                    (50ull * 1000ull * (AkDiskProbeTicksPerSecond() / 1000000ull))) {
                    probe_roundtrip_ticks += probe_delta;
                    probe_served_fast += completed_event_count;
                } else {
                    probe_served_slow += completed_event_count;
                }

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
        probe_drain_calls += 1u;
        probe_drain_ticks += AkDiskProbeTicks() - probe_block_start;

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
            probe_wait_ticks += AkDiskProbeTicks() - probe_block_start;
            continue;
        }

        wait_status = WaitForMultipleObjects(
            active_count,
            wait_handles,
            FALSE,
            wait_ms);
        if (wait_status == WAIT_TIMEOUT) {
            probe_wait_timeouts += 1u;
            probe_wait_ticks += AkDiskProbeTicks() - probe_block_start;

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
                    if (status == AK_STATUS_SUCCESS) {
                        probe_flushes += 1u;
                    } else if (!AkDiskIsStopRequested(disk)) {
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
            probe_wait_event_ticks += AkDiskProbeTicks() - probe_block_start;
            continue;
        }

        probe_wait_ticks += AkDiskProbeTicks() - probe_block_start;
        status = AkFromWin32Error(GetLastError());
        if (!shutting_down) {
            AkDiskRecordCommandFailure(disk, status);
            AkDiskSetBroken(disk, status);
            shutting_down = TRUE;
        }
    }

    {
        double probe_scale;

        probe_scale = 1000000.0 / (double)AkDiskProbeTicksPerSecond();
        fprintf(stderr,
            "AKPROBE read worker=%u slots=%u batches=%u served=%u fast=%u slow=%u "
            "avgbatch=%.2f maxbatch=%u drains=%u timeouts=%u flushes=%u "
            "issue_us=%.0f build_us=%.0f submit_us=%.0f drain_us=%.0f "
            "wait_idle_us=%.0f wait_event_us=%.0f "
            "rt_avg_us=%.1f wall_us=%.0f\n",
            worker->WorkerIndex,
            batch_slot_count,
            probe_batches,
            probe_served,
            probe_served_fast,
            probe_served_slow,
            (probe_batches != 0u) ? ((double)probe_served / (double)probe_batches) : 0.0,
            probe_max_batch,
            probe_drain_calls,
            probe_wait_timeouts,
            probe_flushes,
            (double)probe_issue_ticks * probe_scale,
            (double)probe_build_ticks * probe_scale,
            (double)probe_submit_ticks * probe_scale,
            (double)probe_drain_ticks * probe_scale,
            (double)probe_wait_ticks * probe_scale,
            (double)probe_wait_event_ticks * probe_scale,
            probe_served_fast != 0u
                ? ((double)probe_roundtrip_ticks * probe_scale) / (double)probe_served_fast
                : 0.0,
            probe_loop_start != 0ull
                ? (double)(AkDiskProbeTicks() - probe_loop_start) * probe_scale
                : 0.0);
        fflush(stderr);
    }

    for (context_index = 0u; context_index < AK_READ_BATCH_CONTEXT_COUNT; ++context_index) {
        AkDiskReleaseReadSourceLeases(disk, &batch_contexts[context_index]);
        AkDiskDestroyReadBatchContext(&batch_contexts[context_index]);
    }
    return 0u;
}
