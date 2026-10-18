#include "disk/write/worker/worker.h"

#include "disk/state/state.h"
#include "disk/write/ack/ack.h"
#include "disk/write/slot/slot.h"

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
    AK_WRITE_SLOT_CONTEXT* slot_contexts;
    HANDLE control_file;
    UINT64 session_id;
    AK_STATUS status;
    UINT32 index;
    UINT32 slot_capacity;
    UINT32 small_slot_capacity;
    UINT32 large_slot_count;
    BOOLEAN shutting_down;
    BOOLEAN cancel_issued;
    HANDLE* wait_handles;

    worker = (AK_DISK_WORKER_CONTEXT*)context;
    if ((worker == NULL) || (worker->Disk == NULL) || (worker->SlotCount == 0u)) {
        return 0u;
    }

    disk = worker->Disk;
    slot_contexts = NULL;
    wait_handles = NULL;
    slot_capacity = (UINT32)(YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + disk->Params.WriteSlotBytes);
    /* 混合槽：低索引放全尺寸槽（大块写不被拆碎），其余放 64 KiB 小槽。
       大槽只留四分之一：Q8 级的大块写每 worker 一个就够，小写才是高并发那一侧。 */
    large_slot_count = worker->SlotCount / 4u;
    small_slot_capacity =
        (UINT32)(YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + AK_DISK_SMALL_WRITE_SLOT_BYTES);
    if ((large_slot_count == 0u) ||
        (small_slot_capacity >= slot_capacity) ||
        ((AK_DISK_SMALL_WRITE_SLOT_BYTES % disk->Params.SectorSize) != 0u)) {
        large_slot_count = worker->SlotCount;
    }

    shutting_down = FALSE;
    cancel_issued = FALSE;

    status = AkSessionAcquireTransport(disk->Session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        AkDiskSetBroken(disk, status);
        return 0u;
    }

    slot_contexts = (AK_WRITE_SLOT_CONTEXT*)AkAllocZero(
        (size_t)worker->SlotCount * sizeof(AK_WRITE_SLOT_CONTEXT));
    wait_handles = (HANDLE*)AkAllocZero((size_t)worker->SlotCount * sizeof(HANDLE));
    if ((slot_contexts == NULL) || (wait_handles == NULL)) {
        AkDiskRecordCommandFailure(disk, AK_STATUS_INSUFFICIENT_RESOURCES);
        AkDiskSetBroken(disk, AK_STATUS_INSUFFICIENT_RESOURCES);
        AkDiskCloseWriteContexts(disk, slot_contexts, worker->SlotCount);
        AkFree(slot_contexts);
        AkFree(wait_handles);
        return 0u;
    }

    for (index = 0u; index < worker->SlotCount; ++index) {
        status = AkDiskInitializeWriteSlotContext(
            disk,
            &slot_contexts[index],
            (index < large_slot_count) ? slot_capacity : small_slot_capacity);
        if (status != AK_STATUS_SUCCESS) {
            AkDiskRecordCommandFailure(disk, status);
            AkDiskSetBroken(disk, status);
            AkDiskCloseWriteContexts(disk, slot_contexts, worker->SlotCount);
            AkFree(slot_contexts);
            AkFree(wait_handles);
            return 0u;
        }
    }

    /* 常驻写 worker，每轮批量推进一次当前可见工作：
       投出可用写槽 -> 收割已完成的写槽。
       只要本轮收割到任何完成，就立即开始下一轮，不进入等待；只有确认没有新完成时才
       阻塞等待下一个完成事件。否则刚空出来的写槽要等到下一次完成事件到达才被重新投出，
       在途请求数会在每个等待周期里少一份，队列深度越高这个缺口越明显。 */
    for (;;) {
        UINT32 wait_count;
        DWORD wait_status;
        BOOLEAN drained;

        wait_count = 0u;
        drained = FALSE;

        if (!shutting_down && !AkDiskIsStopRequested(disk)) {
            for (index = 0u; index < worker->SlotCount; ++index) {
                if (slot_contexts[index].Active ||
                    !AkDiskIsRetryReady(slot_contexts[index].RetryTick)) {
                    continue;
                }

                status = AkDiskPostWriteSlotAsync(
                    disk,
                    control_file,
                    session_id,
                    &slot_contexts[index]);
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
                AkDiskCancelActiveWriteSlots(
                    disk,
                    control_file,
                    session_id,
                    slot_contexts,
                    worker->SlotCount);
                cancel_issued = TRUE;
            }
        }

        status = AkDiskDrainCompletedWritePlane(
            disk,
            control_file,
            slot_contexts,
            worker->SlotCount,
            NULL,
            &drained);
        if (status != AK_STATUS_SUCCESS) {
            AkDiskRecordCommandFailure(disk, status);
            AkDiskSetBroken(disk, status);
            shutting_down = TRUE;
        }

        if (drained && !shutting_down) {
            continue;
        }

        for (index = 0u; index < worker->SlotCount; ++index) {
            if (slot_contexts[index].Active) {
                wait_handles[wait_count] = slot_contexts[index].AsyncIo.Overlapped.hEvent;
                wait_count += 1u;
            }
        }

        if (shutting_down && (wait_count == 0u)) {
            break;
        }

        if (wait_count == 0u) {
            Sleep(AK_DISK_SLOT_ENGINE_POLL_MS);
            continue;
        }

        wait_status = WaitForMultipleObjects(
            wait_count,
            wait_handles,
            FALSE,
            AK_DISK_SLOT_ENGINE_POLL_MS);
        if ((wait_status == WAIT_TIMEOUT) ||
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

    AkDiskCloseWriteContexts(disk, slot_contexts, worker->SlotCount);
    AkFree(slot_contexts);
    AkFree(wait_handles);
    return 0u;
}
