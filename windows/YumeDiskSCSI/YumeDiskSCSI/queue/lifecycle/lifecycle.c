#include "lifecycle.h"

#include "..\\..\\media\\media.h"
#include "direct_copy\\watermark.h"

/* 上层编排：把 direct_copy 的暂停/水位、媒体队列取消和 target pending 结算
   拼成一次 abort/reset。具体等待、flush 和状态清理在各自组件里。 */

/* 暂停和恢复之间的摘除/结算。取消路径对已经 Started 的请求只标 Aborted，
   并等正在拷贝的那一笔退出 Media.CopyLock；返回时旧实例的直写都不再可能
   改写介质。 */
static
VOID
DiskSettleAbortedTarget(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 ExpectedInstance,
    _In_ NTSTATUS Status
)
{
    DiskCancelQueuedMediaRequests(Extension, TargetId, ExpectedInstance, Status);
    DiskCompleteTargetPending(Extension, TargetId, ExpectedInstance, Status);
}

BOOLEAN
DiskAbortTargetPending(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 ExpectedInstance,
    _In_ NTSTATUS Status,
    _Out_opt_ UINT64* CopyWatermark
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    UINT64 pausedInstance;
    UINT64 watermark;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets) {
        if (CopyWatermark != NULL) {
            *CopyWatermark = DiskDirectCopyWatermark(extension);
        }
        return FALSE;
    }

    disk = &extension->Disk[TargetId];

    /* 顺序固定：暂停新直写 → 同一临界区取水位 → 摘除/结算 → 恢复。
       水位覆盖 reset 之前接受的写；复位期间才被接受、EventId 更大的写即使
       被摘除，也不会被误认为“reset 之前已开始的拷贝”。pausedInstance 与
       暂停计数同锁取得，resume 只在实例号未变时扣减。 */
    watermark = DiskPauseDirectWritesAndReadWatermark(
        extension,
        TargetId,
        &pausedInstance);
    if (CopyWatermark != NULL) {
        *CopyWatermark = watermark;
    }

    DiskSettleAbortedTarget(extension, TargetId, ExpectedInstance, Status);
    DiskResumeDirectWrites(extension, TargetId, pausedInstance);

    /* 不能因为实例号已经变了就报“没有待等拷贝”：旧实例虽然已经离开
       PendingWrites，它的 DIRECT ACK 拷贝可能还在提交者线程里跑，请求仍挂在
       Media.DirectCopyRequests 上。水位 + 实例号过滤保证只有这次 reset 之前
       属于该实例的拷贝会拖住等待，复用后的新实例 ACK 不算进来。 */
    return DiskDirectCopyPendingFor(disk, ExpectedInstance, watermark);
}

BOOLEAN
DiskAbortAllPending(
    _In_ PVOID DeviceExtension,
    _In_ NTSTATUS Status,
    _Out_opt_ UINT64* CopyWatermark
)
{
    PDEVICE_CONTEXT extension;
    ULONG index;
    /* 只在总线 reset 路径使用；当前上限 255，约占 2 KB 内核栈。
       若未来扩大 MaxTargets，应改为放 adapter 上下文或按需分配。 */
    UINT64 pausedInstances[YUMEDISK_MAX_TARGETS];
    UINT64 watermark;
    BOOLEAN outstanding;

    extension = (PDEVICE_CONTEXT)DeviceExtension;

    /* 总线复位：先把所有 target 的新直写暂停，全部暂停之后再取一个全局
       水位，然后才逐个摘除/结算，最后成对恢复。这样水位读取之后的直接媒体
       写进不了任何 target 的队列，也不会出现“先结算的 target 又接受了
       水位内的新写”的窗口。
       每个 target 的暂停令牌单独保存：某个 target 在复位期间被复用时，
       它的 resume 会因实例号不同而跳过，不影响新实例。MaxTargets 由 adapter
       初始化为 YUMEDISK_MAX_TARGETS，栈上数组按同一上限声明。 */
    for (index = 0; index < extension->MaxTargets; ++index) {
        /* 单 target 的水位返回值这里不用；全部暂停后再取全局水位。 */
        (VOID)DiskPauseDirectWritesAndReadWatermark(
            extension,
            index,
            &pausedInstances[index]);
    }

    watermark = DiskDirectCopyWatermark(extension);
    if (CopyWatermark != NULL) {
        *CopyWatermark = watermark;
    }

    for (index = 0; index < extension->MaxTargets; ++index) {
        DiskSettleAbortedTarget(extension, index, 0ull, Status);
    }

    for (index = 0; index < extension->MaxTargets; ++index) {
        DiskResumeDirectWrites(extension, index, pausedInstances[index]);
    }

    outstanding = FALSE;
    for (index = 0; index < extension->MaxTargets; ++index) {
        if (DiskDirectCopyPendingFor(&extension->Disk[index], 0ull, watermark)) {
            outstanding = TRUE;
        }
    }

    return outstanding;
}
