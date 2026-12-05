#pragma once

#include "..\\..\\..\\core\\protocol.h"

/* reset/abort 的 DIRECT ACK 拷贝屏障：在 PASSIVE 上等旧实例的锁外拷贝结束，
   或把 reset SRB 交给 flush worker 去等。等待范围由 watermark.c 的水位和
   实例过滤决定，本层只负责等待与排队。 */

/* 在 PASSIVE_LEVEL 等该 target（或全部 target）上属于 Instance、且 EventId
   不大于 Watermark 的 DIRECT ACK 拷贝全部结束。没有超时：推进方是驱动自己
   的 DiskSettleWriteAckRange，它在拷贝结束、请求离开 DirectCopyRequests 的
   同一把 WriteQueueLock 内调用 DiskSignalDirectCopyProgress；等待方先清
   事件、再检查谓词，因此不会错过唤醒。拷贝本身是 ≤1MiB、页已锁的同步
   RtlCopyMemory，不依赖任何上游。
   Wake 是调用者自己的事件：flush worker 用 Extension->FlushProgressEvent，
   HwResetBus 用 Extension->DirectCopyResetEvent，两个等待者不会互相清掉
   对方的唤醒。只有调用 IRQL 不允许等待时返回 FALSE（此时没有等待，
   调用方按失败完成 reset）。 */
BOOLEAN
DiskWaitDirectAckCopiesIdle(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 Instance,
    _In_ UINT64 Watermark,
    _In_ PKEVENT Wake
);

/* 把 reset/abort SRB 交给 PASSIVE flush worker，等这次 reset 范围内的
   DIRECT ACK 拷贝结束后完成。TargetId 可以是单个 target 或
   YUME_FLUSH_ALL_TARGETS；Instance 为 0 表示不按实例过滤。
   FALSE 表示请求没有入队（worker 正在停止或内存不足），SRB 仍归调用方。 */
BOOLEAN
DiskQueueDirectAckBarrierSrb(
    _In_ PVOID DeviceExtension,
    _In_ PVOID Srb,
    _In_ ULONG TargetId,
    _In_ UINT64 Instance,
    _In_ UINT64 Watermark
);
