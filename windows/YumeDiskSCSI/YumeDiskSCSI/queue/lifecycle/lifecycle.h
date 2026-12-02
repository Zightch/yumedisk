#pragma once

/* Lifecycle 统一入口。外部（adapter/control/scsi/queue）只包含这个头文件，
   内部按组件目录分工：
   - target/    target 实例与队列状态（state）以及 pending 结算（pending）；
   - direct_copy/ DIRECT ACK 锁外拷贝的水位/暂停（watermark）与等待屏障
                  （barrier）；
   - flush/     排水位（drain）、StopPending 接管 ack（stop）和 worker/
                生产者（worker）。
   本文件只声明上层编排：把 direct_copy 的暂停/水位、target 结算和媒体队列
   取消拼成一次 abort/reset。 */
#include "target\\state.h"
#include "target\\pending.h"
#include "direct_copy\\barrier.h"
#include "flush\\runner.h"

/* abort/reset 的 target 级结算：先暂停该盘直写，摘除还没开始的直接媒体
   请求，再完成批量队列，最后恢复直写。暂停用独立计数，不碰弹出的
   EjectPending。返回值 TRUE 表示还有 DIRECT ACK 的锁外拷贝没有结束（这些
   拷贝在提交者进程上下文、不能从 DISPATCH 等），调用者必须在它们结束之前
   把 reset 报成成功。CopyWatermark 返回本次 reset 的写事件水位，等待端
   只认 EventId 不大于该值的拷贝，reset 之后新接受的写不拖住等待。 */
BOOLEAN
DiskAbortTargetPending(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 ExpectedInstance,
    _In_ NTSTATUS Status,
    _Out_opt_ UINT64* CopyWatermark
);

BOOLEAN
DiskAbortAllPending(
    _In_ PVOID DeviceExtension,
    _In_ NTSTATUS Status,
    _Out_opt_ UINT64* CopyWatermark
);
