/*++
    queue/lifecycle/reset.c - reset / abort。

    HwStartIo 在 DISPATCH 不能等：
      1. 每个 target：置 ResetPaused（新的批量写 / 直写被拒）；
      2. 摘掉还没开始的媒体请求，锁外按取消完成；
      3. 结算 pending 读 / 写 / 批 / 事件槽（STATUS_CANCELLED）；
      4. 若还有 DIRECT 拷贝或已开始的媒体拷贝，reset SRB 保持 pending，
         交给 PASSIVE flush worker 等拷贝归零后完成，再撤掉 ResetPaused。
--*/

#include "../../core/defs.h"

BOOLEAN
YdResetTargets(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ const ULONG *Set,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    ULONG index;

    for (index = 0; index < YD_MAX_TARGETS; index++) {
        if ((Set[index / 32] & (1UL << (index % 32))) == 0) {
            continue;
        }

        YdStateBeginReset(&Adapter->Targets[index]);
        YdMediaCancelUnstarted(&Adapter->Targets[index]);
        YdDataSweepTarget(&Adapter->Targets[index], STATUS_CANCELLED);
        YdEventCancelSlot(&Adapter->Targets[index], STATUS_CANCELLED, TRUE);
    }

    if (YdFlushCopiesDrained(Adapter, Set)) {
        for (index = 0; index < YD_MAX_TARGETS; index++) {
            if ((Set[index / 32] & (1UL << (index % 32))) != 0) {
                YdStateEndReset(&Adapter->Targets[index]);
            }
        }
        if (Srb != NULL) {
            YdSrbComplete(Adapter, Srb, STATUS_SUCCESS);
        }
        return TRUE;
    }

    /* 有锁外 DIRECT 拷贝或已开始的媒体拷贝：交给 PASSIVE flush worker。 */
    {
        YD_FLUSH_JOB *job = YdFlushJobAllocate(Adapter);

        if (job == NULL) {
            for (index = 0; index < YD_MAX_TARGETS; index++) {
                if ((Set[index / 32] & (1UL << (index % 32))) != 0) {
                    YdStateEndReset(&Adapter->Targets[index]);
                }
            }
            if (Srb != NULL) {
                YdSrbComplete(Adapter, Srb, STATUS_INSUFFICIENT_RESOURCES);
            }
            return FALSE;
        }

        RtlZeroMemory(job, sizeof(*job));
        job->Kind = YdFlushKindResetBarrier;
        RtlCopyMemory(job->Targets, Set, sizeof(job->Targets));
        job->Srb = Srb;
        (VOID)YdFlushSubmit(Adapter, job);
        return FALSE;
    }
}
