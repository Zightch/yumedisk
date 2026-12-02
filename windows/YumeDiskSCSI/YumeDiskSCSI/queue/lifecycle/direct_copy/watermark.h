#pragma once

#include "..\\..\\..\\core\\protocol.h"

/* DIRECT ACK 锁外拷贝的水位与暂停状态。这一层只回答“还有哪些旧拷贝没结束”
   和“新直写是否已暂停”，不做等待、不排 flush 请求。拷贝跟踪链是
   YUME_WRITE_REQUEST.CopyLink / Media.DirectCopyRequests，由 target 的
   WriteQueueLock 保护。 */

/* 取 reset 的写事件水位。批量写的 EventId 和直接媒体写的 DirectSeq 都来自
   Extension->NextEventId，赋值和入队在同一把 WriteQueueLock 下完成，所以
   水位之前的写一定已经能被队列看到，水位之后的写是本次 reset 之后才被接受
   的。 */
UINT64
DiskDirectCopyWatermark(
    _In_ PDEVICE_CONTEXT Extension
);

/* 该盘是否还有属于这次 reset 的 DIRECT ACK 锁外拷贝没结束。
   过滤条件（两者都满足）：
   - EventId <= Watermark：写是在 reset 水位之前被接受的。target 在 reset
     期间被复用后，新实例下发的写 EventId 更大，不会被算进来。
   - Instance 为 0 表示总线复位，覆盖所有实例；否则只认 reset 时快照的那个
     实例。旧实例的请求即使已从 PendingWrites 摘除，仍会留在
     Media.DirectCopyRequests 上直到最后一个拷贝结束，因此这里看得到。
   计数/链表由 WriteQueueLock 保护，和 ACK 的“加计数再拷贝”、拷贝结束的
   “减计数再摘除”互斥。IRQL 任意。 */
BOOLEAN
DiskDirectCopyPendingFor(
    _In_ PYUME_DISK Disk,
    _In_ UINT64 Instance,
    _In_ UINT64 Watermark
);

/* 暂停一个 target 的直写，并在同一个 WriteQueueLock 临界区里读取水位。
   两步必须同锁：先暂停再取水位，水位之后的直接媒体写会被暂停挡在队列外；
   如果先取水位再暂停，中间新取号的写可能被 reset 摘掉却已经进入锁外拷贝，
   而等待按“EventId <= 水位”过滤会漏掉它。
   暂停计数而不是布尔值，并发 reset 各自加一并各自减一。
   PausedInstance 返回暂停时 target 的实例号，和计数在同一组临界区
   （InstanceLock -> WriteQueueLock）里取得。resume 只在实例号仍相同且计数
   大于 0 时扣减：target 在 reset 期间被 CreateDisk 复用后，BeginTargetInstance
   已经把计数清 0 并发给新实例；旧 reset 的 resume 看到实例号不同就跳过，
   既不会把计数减成负数，也不会误扣新实例上另一次 reset 的暂停。 */
UINT64
DiskPauseDirectWritesAndReadWatermark(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _Out_ UINT64* PausedInstance
);

VOID
DiskResumeDirectWrites(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 PausedInstance
);
