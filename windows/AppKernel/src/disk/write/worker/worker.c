#include "disk/write/worker/worker.h"

#include "disk/state/state.h"
#include "disk/write/ack/ack.h"
#include "disk/write/slot/slot.h"

/* 每个 worker 一副小槽批 + 一副大槽批：小块写共用一次投递按槽摊薄固定成本，
   1 MiB 写一笔一片不被拆碎。 */
#define AK_WRITE_WORKER_SMALL_COUNT 1u
#define AK_WRITE_WORKER_BATCH_COUNT 2u

UINT32 AkDiskComputeWriteWorkerSlotCount(
    const AK_DISK* disk,
    UINT32 worker_index)
{
    UINT32 worker_count;
    UINT32 base_count;
    UINT32 remainder;

    worker_count = (UINT32)disk->Params.WriteWorkerCount;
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
DWORD WINAPI AkDiskWriteWorkerThreadProc(
    LPVOID context)
{
    AK_DISK_WORKER_CONTEXT* worker;
    AK_DISK* disk;
    AK_WRITE_BATCH_CONTEXT batch_contexts[AK_WRITE_WORKER_BATCH_COUNT];
    HANDLE control_file;
    UINT64 session_id;
    AK_STATUS status;
    UINT32 index;
    UINT32 small_slot_capacity;
    UINT32 large_slot_capacity;
    UINT32 max_small_slots;
    BOOLEAN shutting_down;
    BOOLEAN cancel_issued;
    UINT32 partial_flush_streak;
    /* 一个 worker 长时间只等到空批时逐步放长等待窗口：Q1 下大部分 worker 本来
       就没有写可收，按 10 ms 轮着醒来只会让它们不停去冲刷。一旦收回了槽就
       立即复位，活跃 worker 的等待窗口始终是最短的那个。 */
    DWORD wait_ms;
    /* 临时测量：写批的往返、暂存耗时、等待占比。 */
    UINT64 probe_loop_start;
    UINT64 probe_rt_ticks;
    UINT64 probe_stage_ticks;
    UINT64 probe_drain_ticks;
    UINT64 probe_wait_ticks;
    UINT32 probe_slots;
    UINT32 probe_batches;
    UINT32 probe_flushes;

    worker = (AK_DISK_WORKER_CONTEXT*)context;
    if ((worker == NULL) || (worker->Disk == NULL) || (worker->SlotCount == 0u)) {
        return 0u;
    }

    disk = worker->Disk;
    (void)memset(batch_contexts, 0, sizeof(batch_contexts));

    /* 每个 worker 一副小槽批 + 一副大槽批：
       - 小槽批装 4K~64K 的写，一批 N 个槽共用一个 IOCTL，4K 随机写的
         「投递 + 完成」成本按 N 摊薄；
       - 大槽批只有 1 个槽，1 MiB 写照旧一笔一片，不因为批化被拆碎。
       小槽与大槽尺寸不同，驱动按「装得下这一片的最小槽」选，所以小写永远
       不会占掉大槽。 */
    small_slot_capacity =
        (UINT32)(YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + AK_DISK_SMALL_WRITE_SLOT_BYTES);
    large_slot_capacity =
        (UINT32)(YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + disk->Params.WriteSlotBytes);
    max_small_slots = (UINT32)AkDiskInitialWriteBatchSlots(&disk->Params);
    if (max_small_slots == 0u) {
        max_small_slots = 1u;
    }

    shutting_down = FALSE;
    cancel_issued = FALSE;
    partial_flush_streak = 0u;
    wait_ms = AK_DISK_SLOT_ENGINE_POLL_MS;
    probe_loop_start = 0ull;
    probe_rt_ticks = 0ull;
    probe_stage_ticks = 0ull;
    probe_drain_ticks = 0ull;
    probe_wait_ticks = 0ull;
    probe_slots = 0u;
    probe_batches = 0u;
    probe_flushes = 0u;

    status = AkSessionAcquireTransport(disk->Session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        AkDiskSetBroken(disk, status);
        return 0u;
    }

    status = AK_STATUS_SUCCESS;
    for (index = 0u; index < AK_WRITE_WORKER_BATCH_COUNT; ++index) {
        BOOLEAN large;

        large = (index >= AK_WRITE_WORKER_SMALL_COUNT);
        status = AkDiskInitializeWriteBatchContext(
            disk,
            &batch_contexts[index],
            large ? 1u : max_small_slots,
            large ? large_slot_capacity : small_slot_capacity,
            worker->WorkerIndex + 1u);
        if (status != AK_STATUS_SUCCESS) {
            break;
        }
    }
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        AkDiskSetBroken(disk, status);
        for (index = 0u; index < AK_WRITE_WORKER_BATCH_COUNT; ++index) {
            AkDiskDestroyWriteBatchContext(&batch_contexts[index]);
        }
        return 0u;
    }

    /* 常驻写 worker，每轮批量推进一次当前可见工作：
       投出空闲的批 -> 收割已完成的批（逐槽暂存、组 ack）。
       只要本轮收割到任何完成，就立即开始下一轮，不进入等待；只有确认没有
       新完成时才阻塞等待下一个完成事件，等待超时就请微端口把未满批冲刷掉。 */
    for (;;) {
        UINT32 wait_count;
        DWORD wait_status;
        BOOLEAN drained;

        if (probe_loop_start == 0ull) {
            probe_loop_start = AkDiskProbeTicks();
        }

        wait_count = 0u;
        drained = FALSE;

        if (!shutting_down && !AkDiskIsStopRequested(disk)) {
            for (index = 0u; index < AK_WRITE_WORKER_BATCH_COUNT; ++index) {
                AK_WRITE_BATCH_CONTEXT* batch_context;
                UINT32 slot_count;

                batch_context = &batch_contexts[index];
                if (batch_context->Active ||
                    !AkDiskIsRetryReady(batch_context->RetryTick)) {
                    continue;
                }

                slot_count = (index < AK_WRITE_WORKER_SMALL_COUNT)
                    ? (UINT32)disk->WriteBatchSlotCount
                    : 1u;
                if (slot_count == 0u) {
                    slot_count = 1u;
                }

                status = AkDiskPostWriteBatchAsync(
                    disk,
                    control_file,
                    session_id,
                    batch_context,
                    slot_count);
                if (status != AK_STATUS_SUCCESS) {
                    AkDiskRecordCommandFailure(disk, status);
                    AkDiskSetBroken(disk, status);
                    shutting_down = TRUE;
                    break;
                }
            }
        } else {
            shutting_down = TRUE;
            if (!cancel_issued) {
                for (index = 0u; index < AK_WRITE_WORKER_BATCH_COUNT; ++index) {
                    AkDiskCancelActiveWriteBatch(
                        disk,
                        control_file,
                        session_id,
                        &batch_contexts[index]);
                }
                cancel_issued = TRUE;
            }
        }

        {
            UINT64 probe_drain_start;

            probe_drain_start = AkDiskProbeTicks();
            for (index = 0u; index < AK_WRITE_WORKER_BATCH_COUNT; ++index) {
                AK_WRITE_BATCH_CONTEXT* batch_context;
                UINT32 filled_count;
                UINT32 pending_count;
                UINT32 posted_count;

                batch_context = &batch_contexts[index];
                if (!batch_context->Active ||
                    (WaitForSingleObject(
                         batch_context->AsyncIo.Overlapped.hEvent,
                         0u) != WAIT_OBJECT_0)) {
                    continue;
                }

                posted_count = batch_context->PostedSlotCount;
                filled_count = 0u;
                pending_count = 0u;
                status = AkDiskHandleWriteBatchCompletion(
                    disk,
                    control_file,
                    batch_context,
                    &filled_count,
                    &pending_count,
                    &probe_rt_ticks,
                    &probe_stage_ticks);
                if (status != AK_STATUS_SUCCESS) {
                    AkDiskRecordCommandFailure(disk, status);
                    AkDiskSetBroken(disk, status);
                    shutting_down = TRUE;
                    continue;
                }

                drained = TRUE;
                probe_batches += 1u;

                if (filled_count == 0u) {
                    continue;
                }

                wait_ms = AK_DISK_SLOT_ENGINE_POLL_MS;
                probe_slots += filled_count;

                if (filled_count < posted_count) {
                    /* 没满就回来了：这是冲刷的结果。连续几次都攒不满才收缩，
                       躲开启动/换挡瞬间的少量在飞请求。 */
                    partial_flush_streak += 1u;
                    if (partial_flush_streak >= 3u) {
                        AkDiskShrinkWriteBatchSlots(disk, filled_count);
                    }
                } else {
                    partial_flush_streak = 0u;
                    /* 「填满」本身不证明还有并发：1 格批在任何负载下都会被
                       填满。只有驱动回报排队写还够再填满一整批，才说明批大小
                       确实小于 offered depth。 */
                    if (pending_count >= posted_count) {
                        AkDiskGrowWriteBatchSlots(
                            disk,
                            (LONG)batch_context->SlotCount,
                            pending_count);
                    }
                }
            }
            probe_drain_ticks += AkDiskProbeTicks() - probe_drain_start;
        }

        if (drained && !shutting_down) {
            continue;
        }

        {
            HANDLE wait_handles[AK_WRITE_WORKER_BATCH_COUNT];

            for (index = 0u; index < AK_WRITE_WORKER_BATCH_COUNT; ++index) {
                if (batch_contexts[index].Active) {
                    wait_handles[wait_count] =
                        batch_contexts[index].AsyncIo.Overlapped.hEvent;
                    wait_count += 1u;
                }
            }

            if (shutting_down && (wait_count == 0u)) {
                break;
            }

            if (wait_count == 0u) {
                UINT64 probe_wait_start;

                probe_wait_start = AkDiskProbeTicks();
                Sleep(wait_ms);
                probe_wait_ticks += AkDiskProbeTicks() - probe_wait_start;
                continue;
            }

            {
                UINT64 probe_wait_start;

                probe_wait_start = AkDiskProbeTicks();
                wait_status = WaitForMultipleObjects(
                    wait_count,
                    wait_handles,
                    FALSE,
                    wait_ms);
                probe_wait_ticks += AkDiskProbeTicks() - probe_wait_start;
            }
        }

        if (wait_status == WAIT_TIMEOUT) {
            if (!shutting_down) {
                /* 批在窗口里没攒满：请微端口把该 target 上所有未满批完成掉。
                   一个窗口里只发一条，被别的 worker 抢先发过就接着等。 */
                if (AkDiskTryClaimWriteFlush(disk)) {
                    status = AkProtocolFlushWriteBatches(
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
            (wait_status < (WAIT_OBJECT_0 + wait_count))) {
            continue;
        }

        if (wait_status == WAIT_FAILED) {
            status = AkFromWin32Error(GetLastError());
            if (!shutting_down) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                shutting_down = TRUE;
            }
        }
    }

    {
        double probe_scale;

        probe_scale = 1000000.0 / (double)AkDiskProbeTicksPerSecond();
        fprintf(stderr,
            "AKPROBE write worker=%u slots=%u batches=%u completions=%u "
            "avg_rt_us=%.1f avg_stage_us=%.1f avgbatch=%.2f flushes=%u "
            "drain_us=%.0f wait_us=%.0f wall_us=%.0f\n",
            worker->WorkerIndex,
            max_small_slots,
            probe_batches,
            probe_slots,
            (probe_slots != 0u)
                ? ((double)probe_rt_ticks * probe_scale) / (double)probe_slots
                : 0.0,
            (probe_slots != 0u)
                ? ((double)probe_stage_ticks * probe_scale) / (double)probe_slots
                : 0.0,
            (probe_batches != 0u)
                ? ((double)probe_slots / (double)probe_batches)
                : 0.0,
            probe_flushes,
            (double)probe_drain_ticks * probe_scale,
            (double)probe_wait_ticks * probe_scale,
            probe_loop_start != 0ull
                ? (double)(AkDiskProbeTicks() - probe_loop_start) * probe_scale
                : 0.0);
        fflush(stderr);
    }

    for (index = 0u; index < AK_WRITE_WORKER_BATCH_COUNT; ++index) {
        AkDiskReleaseWriteBatchTargets(disk, &batch_contexts[index], TRUE);
        AkDiskDestroyWriteBatchContext(&batch_contexts[index]);
    }
    return 0u;
}
