#pragma once

#include <windows.h>
#include <winioctl.h>
#include <stddef.h>

#include "appkernel.h"
#include "yumedisk_proto.h"

/* 驱动在消息头里返回的原始 NTSTATUS。AkProtocolSendShortCommand 直接把它
   当作 AK_STATUS 交回，所以重试判断按这些值比较，不经过 Win32 映射。 */
#define AK_STATUS_DELETE_PENDING ((AK_STATUS)0xC0000056L)
#define AK_STATUS_SHARING_VIOLATION ((AK_STATUS)0xC0000043L)

typedef struct AK_RESPONSE_QUEUE {
    UINT32 InitialCapacity;
    AK_RESPONSE* Items;
    UINT32 Capacity;
    UINT32 Head;
    UINT32 Count;
    HANDLE WaitEvent;
} AK_RESPONSE_QUEUE;

typedef struct AK_SESSION_NOTICE_QUEUE {
    UINT32 InitialCapacity;
    AK_SESSION_NOTICE* Items;
    UINT32 Capacity;
    UINT32 Head;
    UINT32 Count;
    BOOLEAN BrokenQueued;
    HANDLE WaitEvent;
} AK_SESSION_NOTICE_QUEUE;

typedef struct AK_DISK_WORKER_CONTEXT {
    struct AK_DISK* Disk;
    UINT32 WorkerIndex;
    UINT32 WorkerKind;
    UINT32 SlotCount;
} AK_DISK_WORKER_CONTEXT;

typedef struct AK_WRITE_EVENT_RECORD AK_WRITE_EVENT_RECORD;
struct AK_DISK_ENTRY;

struct AK_SESSION {
    AK_OPEN_PARAMS OpenParams;
    AK_SESSION_STATE State;
    AK_SESSION_STATS Stats;
    AK_RESPONSE_QUEUE ResponseQueue;
    AK_SESSION_NOTICE_QUEUE SessionNoticeQueue;
    SRWLOCK Lock;
    /* 会话生命周期门。共享：AkDiskCreate / AkDiskRemove；
       独占：AkSessionRemoveAllDisks / AkSessionClose / 会话销毁。它把“创建
       或单盘拆除”与“会话级 sweep”线性化：sweep 看到的一定是完整注册的盘，
       create 也不会在注册后继续被 sweep 释放。
       Notify / Report 故意不取这把门：它们可能在 worker 的宿主回调同步栈上
       调用，取共享门会与 close 的“持独占门等 worker join”形成死锁；它们靠
       盘 pin + 盘 entry 的会话引用 + Running/retired 复查保活。 */
    SRWLOCK LifecycleLock;
    HANDLE ControlFile;
    HANDLE StopEvent;
    HANDLE HeartbeatThread;
    /* 会话级事件通道：整个会话只有一个挂起的事件提交，记录自带 TargetId。
       事件线程与心跳线程同型，由 AkOpen/AkClose 启动和停止。上下文（消息
       缓冲、OVERLAPPED、4 KiB 记录缓冲）是会话私有的，不按盘分配。 */
    HANDLE EventThread;
    struct AK_SESSION_EVENT_CONTEXT* EventContext;
    YUMEDISK_KMDF_INFO KmdfInfo;
    YUMEDISK_SCSI_INFO ScsiInfo;
    /* 盘 entry 链表。数据锁是 Lock：注册、注销、target 查重、DiskCount 都在
       Lock 下完成。LifecycleLock 独占门是更强的生命周期条件：sweep 持独占门
       遍历时所有会改链表的 create/remove 都被挡在共享门外，因此不需要再取
       Lock；不要把这理解成“链表由两把锁各自保护”。 */
    struct AK_DISK_ENTRY* DiskListHead;
    UINT64 NextDiskRuntimeId;
    UINT64 NextTxId;
    /* 会话句柄引用排空。AkClose 在独占门内 retire 会话 entry，然后在门外
       等 entry->Refs 降到 1（只剩 close 自己）再销毁资源、释放 session。
       PinLock 是叶子锁：只用于引用计数递减与 close 等待。 */
    SRWLOCK PinLock;
    CONDITION_VARIABLE PinDrainCondition;
};

struct AK_DISK {
    struct AK_SESSION* Session;
    AK_DISK_PARAMS Params;
    AK_DISK_OPS DiskOps;
    void* DiskCtx;
    AK_DISK_STATE State;
    AK_DISK_STATS Stats;
    SRWLOCK Lock;
    HANDLE StopEvent;
    HANDLE* ReadWorkerThreads;
    HANDLE* WriteWorkerThreads;
    AK_DISK_WORKER_CONTEXT* ReadWorkerContexts;
    AK_DISK_WORKER_CONTEXT* WriteWorkerContexts;
    SRWLOCK WriteTrackLock;
    AK_WRITE_EVENT_RECORD* ActiveWriteEvents;
    AK_WRITE_EVENT_RECORD* FinalizedWriteEventsHead;
    AK_WRITE_EVENT_RECORD* FinalizedWriteEventsTail;
    UINT32 FinalizedWriteEventCount;
    UINT32 PrimedReadSlotDepth;
    /* Slots one read worker asks for per batch. Starts at
       min(YUMEDISK_READ_BATCH_MAX_SLOTS, ceil(QueueDepth / ReadWorkerCount)) and
       then follows AIMD: a flush that comes back with fewer events than the
       batch had slots proves the configured batch is larger than the real
       concurrency, so it is lowered; a batch that fills grows it back by one,
       up to the per-worker capacity. Grow is held off for a while after a
       shrink because probing with one extra slot costs a full 10 ms wait when
       the concurrency is really one, which would otherwise keep Q1 bouncing
       between one and two slots. */
    volatile LONG ReadBatchSlotCount;
    volatile LONG64 ReadBatchGrowTick;
    /* QPC tick of the last read-batch flush any worker sent. One flush finishes
       every pending batch of the target, so letting each idle worker send its
       own only stacks synchronous control commands on the stack thread that has
       to complete the batches. */
    volatile LONG64 ReadFlushTick;
    /* Slots one write worker asks for per small-slot batch. Same AIMD as the
       read side: a flush that comes back with fewer slots than the batch had
       proves the batch is larger than the offered write depth, so it is
       lowered; a full batch with writes still waiting in the driver grows it.
       Buffer capacity is sized for the maximum, so growing never reallocates. */
    volatile LONG WriteBatchSlotCount;
    volatile LONG64 WriteBatchGrowTick;
    volatile LONG64 WriteFlushTick;
    /* 停机闸门：worker 在调用宿主回调（read_bytes / read_source /
       release_read_sources / on_event / write_target / stage_write /
       acquire_write_slot_buffer）前先登记，返回后注销。归还类回调
       （release_write_slot_buffer / release_write_targets）走必须执行入口，
       闸门关闭后仍然执行，只登记计数。停 worker 超出预算时先关闸，等已经
       进入的回调返回，之后才把盘交回宿主。会话事件线程不属于盘 worker，
       teardown 每次都会关闸并等它已经进入的 on_event 返回。宿主因此可以在
       AkRemoveDisk 返回之后释放 disk_ctx，而迟到的 I/O 完成不会再解引用它。 */
    volatile LONG HostCallbacksActive;
    volatile LONG HostCallbacksBlocked;
    /* 只读等待探针。写入只发生在进入等待、阶段切换和 worker 退出时，
       不在重试循环里逐次记录；AkQueryDiskWaitState 只做非阻塞快照。
       嵌套等待（RemoveRetry -> Teardown -> StopWorkers join）用固定深度
       栈保存外层阶段及其起始 tick，离开内层后恢复外层而不是清成 Idle。 */
#define AK_DISK_WAIT_STACK_DEPTH 8u
    volatile LONG WaitStage;
    volatile LONG WaitDepth;
    volatile LONG WaitStageStack[AK_DISK_WAIT_STACK_DEPTH];
    volatile LONG64 WaitTickStack[AK_DISK_WAIT_STACK_DEPTH];
    volatile LONG WaitGeneration;
    volatile LONG WaitTargetId;
    volatile LONG WaitWorkersRemaining;
    volatile LONG WaitWorkersTotal;
    volatile LONG64 WaitStartTick;
};

/* 停机预算：一个盘上所有 worker 退出的总时间上限。worker 自身只对在飞 IO 发
   CancelIoEx，不自行放弃；真正的时间闸门在 join 这一侧。超预算时调用方保留盘
   对象（含 worker 数组/上下文/事件句柄），宁可泄漏也不能让线程回头访问已经
   freed 的内存。 */
#define AK_DISK_STOP_JOIN_BUDGET_MS 5000u

void* AkAllocZero(size_t size);
void AkFree(void* ptr);
AK_STATUS AkFromWin32Error(DWORD error);

/* 停机只有两个结果：全部 worker 已退出，或者本函数不返回。debug 构建给
   每个阶段一个预算，超预算先关宿主回调闸门、等已进入的回调返回，再给一次
   join 预算，仍收不干净就记录后触发调试断点；release 构建没有预算，join
   一直等到 worker 退出，收不干净时停住不返回。调用方不需要再判断返回，
   也不存在“保留盘对象”的分支。 */
VOID AkDiskStopWorkers(
    AK_DISK* disk);

/* 拆盘共用路径：置 AkStateClosed、停 worker、释放盘对象内部的 worker/事件
   资源。它不释放对象内存：对象由句柄 entry 的最后一个 pin 回收。
   AkDiskRemove 与会话 sweep 都用它，避免两条 teardown 分叉。停机没有失败
   返回：worker 停不下来时本函数不返回，不会把仍被引用的对象交回宿主。
   stage 参数让会话级清扫在探针里显示为 SessionSweep，而不是单盘 Teardown。 */
VOID AkDiskTeardownEntry(
    struct AK_DISK_ENTRY* entry,
    AK_STATUS remove_status,
    AK_DISK_WAIT_STAGE stage);

/* 等待阶段探针入口。Enter 压入当前阶段并记录目标/起始 tick；Leave 弹出并
   恢复外层阶段（最外层恢复为 Idle）。Transition 在同一层内换阶段（例如
   Join -> HostCallbackDrain -> Rejoin），不改变外层。都不参与控制流。 */
void AkDiskWaitEnter(
    AK_DISK* disk,
    AK_DISK_WAIT_STAGE stage);

void AkDiskWaitTransition(
    AK_DISK* disk,
    AK_DISK_WAIT_STAGE stage);

void AkDiskWaitLeave(
    AK_DISK* disk);

/* 宿主回调闸门。Enter 返回 FALSE 表示停机闸门已关闭，调用方必须跳过宿主
   回调（按失败/不支持处理）。登记成功必须配对调用 Leave。 */
BOOLEAN AkDiskEnterHostCallback(
    AK_DISK* disk);

/* 必须执行入口：闸门关闭时仍然进入宿主，用于归还缓冲和媒体租约。调用方
   必须配对 AkDiskLeaveHostCallback。 */
BOOLEAN AkDiskEnterHostCallbackMustRun(
    AK_DISK* disk);

void AkDiskLeaveHostCallback(
    AK_DISK* disk);

void AkDiskBlockHostCallbacks(
    AK_DISK* disk);

BOOLEAN AkDiskHostCallbacksIdle(
    AK_DISK* disk);
