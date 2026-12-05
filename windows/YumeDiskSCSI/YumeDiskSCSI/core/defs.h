#pragma once

#include <ntddk.h>
#include <storport.h>
#include <ntddscsi.h>

#include "..\..\..\shared\yumedisk_proto.h"

#define DRIVER_NAME "YumeDiskSCSI"
#define MEM_TAG 'SDmY'

/* Upper bound for one SRB transfer. Matches the AppKernel write_slot_bytes
   default of 1 MiB so that one upper layer read or write maps to one slot.
   The physical break count leaves room for a 1 MiB buffer that is not
   contiguous at 4 KiB page granularity. */
#define YUMEDISK_SCSI_MAX_TRANSFER_BYTES (1024u * 1024u)
#define YUMEDISK_SCSI_MAX_TRANSFER_PAGES 0x200u

typedef struct _REPORT_LUNS_DATA {
    UINT32 LunListLength;
    UINT32 Reserved;
    UINT64 Entry[1];
} REPORT_LUNS_DATA, *PREPORT_LUNS_DATA;

/* Who is told when a deferred slot command finally completes. The miniport IOCTL
   path completes the owning SRB through Storport, so Srb is set and the callback
   fields stay clear. The direct control endpoint has no SRB and calls back into
   the KMDF instead, with the context and token the submitter named. Command is
   the message command to echo in the SRB status. */
typedef struct _YUME_SLOT_OWNER {
    PSTORAGE_REQUEST_BLOCK Srb;
    UINT64 Token;
    UINT64 CompletionContext;
    UINT64 CompletionRoutine;
    ULONG Command;
} YUME_SLOT_OWNER, *PYUME_SLOT_OWNER;

/* One pending READ_BATCH control request. The request owns the output buffer
   named by ResultVa and completes exactly once, when its last slot is filled,
   when the app flushes it, or when the app cancels it. NextSlot is the index of
   the next event to write, so it doubles as the number of events filled.
   GroupId is the fill group its poster belongs to (see DiskDrainReadSlots). */
typedef struct _YUME_READ_BATCH {
    LIST_ENTRY Link;
    YUME_SLOT_OWNER Owner;
    UINT64 BatchId;      /* Header.TxId of the request that posted it */
    UINT64 ResultVa;
    UINT32 ResultCapacity;
    ULONG SlotCount;
    ULONG NextSlot;
    ULONG GroupId;
} YUME_READ_BATCH, *PYUME_READ_BATCH;

/* One pending WRITE_BATCH control request. Every slot of the batch lives in the
   request's output buffer at ResultVa + sizeof(RESULT) + i * SlotCapacity, and
   the request completes exactly once: when its last slot is filled, when the
   app flushes it, or when the app cancels it. NextSlot is the index of the next
   slot to write, so it doubles as the number of slots that carry data. */
typedef struct _YUME_WRITE_BATCH {
    LIST_ENTRY Link;
    YUME_SLOT_OWNER Owner;
    UINT64 BatchId;      /* Header.TxId of the request that posted it */
    UINT64 ResultVa;
    UINT32 ResultCapacity;
    ULONG SlotCount;
    ULONG SlotCapacity;
    ULONG NextSlot;
    /* 已占位、payload 还在写的槽数。批留在投递表里继续收写，只有这个计数
       归零时才能完成，否则应用可能拿到还没落地的槽。 */
    ULONG InFlight;
    /* PendingWrites 在批刚填满时的快照。完成时队列多半已经被排空，用它把
       「还有多少写等着」如实报给应用的 AIMD，否则批永远长不大。 */
    ULONG PendingAtFull;
    ULONG GroupId;
    BOOLEAN FlushRequested;
    BOOLEAN CancelRequested;
    BOOLEAN Failed;
} YUME_WRITE_BATCH, *PYUME_WRITE_BATCH;

typedef struct _YUME_DISK_QUEUE_STATE {
    KSPIN_LOCK ReadQueueLock;
    KSPIN_LOCK WriteQueueLock;
    LIST_ENTRY PostedReadBatches;
    LIST_ENTRY PendingReads;
    LIST_ENTRY PostedWriteBatches;
    LIST_ENTRY PendingWrites;
    ULONG PendingReadCount;
    ULONG PendingWriteCount;
    ULONG WriteSlotPayloadBytes;
    /* Group that was last served by DiskDrainReadSlots, so the next read goes
       to a different group and every worker keeps getting its share. */
    ULONG LastReadGroup;
} YUME_DISK_QUEUE_STATE, *PYUME_DISK_QUEUE_STATE;

typedef struct _YUME_DISK_EVENT_SLOT_STATE {
    KSPIN_LOCK Lock;
    PSTORAGE_REQUEST_BLOCK PendingSrb;
    UINT64 PendingToken;
    UINT64 PendingCompletionContext;
    UINT64 PendingCompletionRoutine;
    UINT64 SlotId;
    UINT64 KernelVa;
    UINT32 Capacity;
} YUME_DISK_EVENT_SLOT_STATE, *PYUME_DISK_EVENT_SLOT_STATE;

/* Queue depth advertised for each virtual LUN. */
#define YUMEDISK_MAX_QUEUE_DEPTH 64u

/* 每盘直接媒体 I/O 的队列和 worker。多盘不能共享 adapter 级数据面队列：
   一个盘等待介质页时，其它盘的 worker 仍要继续推进。线程按需启动：建盘
   给出 section 视图时（或第一次直写到达时）用 InterlockedCompareExchange
   选出唯一一个排 work item 的调用者，work item 在 PASSIVE_LEVEL 建线程
   （CreateDisk 可能跑在 HwStartIo 的 DISPATCH_LEVEL，不能直接建线程）。
   target 复用时沿用同一个 worker，卸载时统一停止。 */
#define YUME_MEDIA_WORKER_NONE 0
#define YUME_MEDIA_WORKER_CREATING 1
#define YUME_MEDIA_WORKER_READY 2

typedef struct _YUME_DISK_MEDIA_WORKER {
    PVOID DeviceExtension;
    ULONG TargetId;
    KSPIN_LOCK QueueLock;
    /* 真正访问介质视图的拷贝闸门。worker 在锁定页之后、RtlCopyMemory 之前
       取这把锁，reset 在标完 Aborted 后也取一次：两者必有一个先拿到锁。
       worker 先拿到时 reset 等这次拷贝结束才返回；reset 先拿到时 worker
       醒来后在闸门内看到 Aborted，不再碰介质。锁内只做一次已锁页的拷贝，
       不嵌套 QueueLock/WriteQueueLock，锁顺序保持独立。 */
    KSPIN_LOCK CopyLock;
    /* 正在锁外执行 DIRECT ACK 拷贝的写请求链，经 YUME_WRITE_REQUEST.CopyLink
       挂入，只在请求的 DirectCopiesPending > 0 期间存在。ACK 在提交者进程
       上下文里把宿主映射载荷写进介质，不能像 worker 拷贝那样用 CopyLock 把
       IRQL 抬到 DISPATCH，所以 reset 不抢锁，而是等这些请求的拷贝计数归零。
       这条链由 Disk->Queue.WriteQueueLock 保护（不是 Media.QueueLock）：
       DirectCopiesPending 的增减、请求从 PendingWrites 的摘除、以及 reset 的
       水位扫描都在同一把锁下，reset 不会漏掉“已决定拷贝、还没开始拷”的窗口。
       target 复用不清这条链：旧实例的请求即使已经离开 PendingWrites，也留在
       这里直到最后一个拷贝结束；等待端按请求的 EventId 水位过滤，复位之后才
       被应用的写（EventId 更大）不会算进上一次等待。
       请求离开这条链（DirectCopiesPending 归零）时，结算点在 WriteQueueLock
       内调用 DiskSignalDirectCopyProgress 唤醒等待方；屏障没有 deadline，
       推进方就是这里。 */
    LIST_ENTRY DirectCopyRequests;
    /* worker 对队头只标记 Started 而不摘下，拷贝完成后才摘除：排空水位
       检查因此能看到正在拷贝的那一笔。 */
    LIST_ENTRY Queue;
    KEVENT Event;
    HANDLE ThreadHandle;
    PVOID ThreadObject;
    volatile LONG Stop;
    /* adapter 卸载开始后置位，本代设备不再创建 worker：停止路径已经把
       State 归零，若此时还有一笔迟到的直写进来，DiskMediaTryServe 会退回
       批量路径，而不是重新拉起线程。 */
    volatile LONG Shutdown;
    volatile LONG State;
    /* 建线程的 work item 和它的完成信号。State 停在 CREATING 时，停止
       路径等 StartEvent，避免 work item 在 worker 停掉之后才建出线程。 */
    WORK_QUEUE_ITEM StartWork;
    KEVENT StartEvent;
} YUME_DISK_MEDIA_WORKER, *PYUME_DISK_MEDIA_WORKER;

/* 每个 target 的生命周期状态。它是 Present / Removing 的唯一来源：
   - Present  == (State == YumeTargetReady)
   - Removing == (State == YumeTargetRemoving || State == YumeTargetAbandoned)
   状态只在作业执行体里转移（见 core/job.c），写入一律在 InstanceLock 内。
   读入口可以在任何 IRQL 直接读（对齐的 LONG 读是原子的）。 */
typedef enum _YUME_TARGET_STATE {
    YumeTargetEmpty = 0,   /* 没有盘，没有作业 */
    YumeTargetCreating,    /* 建盘作业执行中 */
    YumeTargetReady,       /* 盘可用 */
    YumeTargetRemoving,    /* 拆盘作业执行中 */
    YumeTargetAbandoned,   /* 适配器停止/意外移除，等待清空 */
} YUME_TARGET_STATE;

typedef struct _YUME_DISK {
    UINT64 Size;
    KSPIN_LOCK BufferLock;
    YUME_DISK_QUEUE_STATE Queue;
    YUME_DISK_EVENT_SLOT_STATE EventSlot;
    YUME_DISK_MEDIA_WORKER Media;
    UINT64 SectorCount;
    UINT32 SectorSize;
    UINT32 ReadSplitBytes;
    /* Media section mapped into system space. When MediaBase is set, read and
       write SRBs are served from this view instead of the batch queue. The
       view stays pageable; the per-disk PASSIVE_LEVEL media worker probes and
       locks the touched pages before each copy. MediaRundown keeps the view
       alive until every direct I/O has left. */
    PVOID MediaBase;
    /* Bytes covered by the mapped view. */
    UINT64 MediaSize;
    EX_RUNDOWN_REF MediaRundown;
    /* 视图拆除拆成两段：DiskDetachDiskStorage 只清 MediaBase/MediaSize 并
       返回旧基址，任何 IRQL 都安全；等 rundown 排空、MmUnmapViewInSystemSpace
       和 ExReInitializeRundownProtection 都要求 PASSIVE，由下面这个每盘
       work item 完成。HwStartIo 跑在 DISPATCH，调用链里不能再出现那两个
       PASSIVE-only API。

       已摘下、还没释放的视图按 detach 顺序挂在 PendingMediaViews 上，由
       PendingMediaLock 保护；同一盘最多只有一个 work item 在排队或运行
       （StorageReleaseQueued），其余 detach 只挂链，由它顺序排空。
       StorageReleaseShutdown 在 adapter 卸载时置位：此后新 detach 只挂链、
       不再排 work item，残留视图由 DiskShutdownTargetStorage 在 PASSIVE
       同步排空。

       锁顺序：Detach 只取 BufferLock；挂链/取基址只取 PendingMediaLock；
       真正等待 rundown 时两把锁都不持有。释放 work item 的信号在
       PendingMediaLock 内发出，卸载等待方在同一把锁内观察 Queued，因此
       不会丢掉“work item 正在收尾”的唤醒。 */
    WORK_QUEUE_ITEM StorageReleaseWork;
    KEVENT StorageReleaseEvent;
    LIST_ENTRY PendingMediaViews;
    KSPIN_LOCK PendingMediaLock;
    volatile LONG StorageReleaseQueued;
    volatile LONG StorageReleaseShutdown;
    /* work item 回调反查 adapter 上下文：YUME_DISK 嵌在
       DEVICE_CONTEXT.Disk[] 里，没有现成的反向指针。 */
    PVOID DeviceExtension;
    BOOLEAN Configured;
    /* 生命周期状态。Present / Removing 由它派生，不再单独维护；写入只在
       作业执行体里进行，且一律在 InstanceLock 内。 */
    volatile LONG State;
    /* 实例号：每次 CreateDisk 复用 target 时递增。按 TargetId 异步到达的
       结算、事件投递和弹出清理先在 InstanceLock 下取快照/复查；旧实例的
       迟到操作看到实例号已变，只完成自己持有的对象，不再改动新盘的队列
       和事件。 */
    KSPIN_LOCK InstanceLock;
    volatile LONG64 Instance;
    /* 系统已经枚举到这个实例（INQUIRY / PnP start）。PnP 移除通知和 SCSI
       INQUIRY 都不带实例号，驱动无法从通知本身知道它属于哪一代实例；这条
       契约是唯一依据：CreateDisk 递增实例号时在这里清 0，之后第一次
       INQUIRY / PnP start 重新置 1，所以“在新实例被枚举之前到达的移除
       通知属于上一个实例”。全部写入（重置和置位）都在 InstanceLock 内完成，
       读方在同一把锁内连同实例号一起取快照：看到的永远是某一代实例的确定
       状态，不会读到复位与置位交错的中间态。
       已知边界：旧实例迟到的 INQUIRY 与新实例的第一次枚举在协议上不可区分，
       两者落到同一个标志位；这是 PnP 通知不带实例号带来的，本层不另加推理。 */
    volatile LONG SystemConfirmed;
    /* 弹出（START STOP UNIT, LoEj=1）已经在等待排空和接管 ack：新写在这里
       被拒绝，排空计数因此只会减少，弹出不会被持续到达的写拖住。成功后
       保留到 target 被移除或重置；失败时在完成 SRB 之前清除，重试不会被
       上一次完成抹掉。 */
    volatile LONG EjectPending;
    /* reset/abort 期间的直写暂停计数：大于 0 时新的直接媒体写不再入队，
       已入队的由 DiskAbortTargetPending 摘除。和 EjectPending 分开，reset
       的暂停/恢复因此不会误清一次正在进行的弹出。由 WriteQueueLock 保护；
       写入口在锁外做一次快速拒绝时需要读它，所以标成 volatile，
       WriteQueueLock 内的复查仍是最终判定。 */
    volatile LONG DirectWritePause;
    BOOLEAN ReadOnly;
    BOOLEAN PendingDataChangedUa;
    /* 没有挂起的 event slot 时按 EventKind 分别记录，应用下一次投递 slot 时
       先交付 StopPending 再交付 TargetRemoved，两者不会互相覆盖。
       PendingStopEventAttempt 是这条 latch 的 StopPending attempt，交付时
       写进 YUMEDISK_DISK_EVENT.Flags。由 EventSlot.Lock 保护。 */
    volatile LONG PendingStopEvent;
    LONG PendingStopEventStatus;
    LONG PendingStopEventAttempt;
    volatile LONG PendingTargetRemoved;
    LONG PendingTargetRemovedStatus;
    /* 弹出接管 attempt 号：每次 DiskWaitStopAck 开始时递增，写进
       StopPending 的 Flags。应用回 AdoptStagingAck 时把该编号放在
       Reserved 里；只有与当前等待的编号一致才接受，上一次超时后才到的
       ack 不会落进新一次的 3 秒窗口。跨 target 复用单调递增，不清零。
       由 EventSlot.Lock 保护。 */
    volatile LONG StopAttempt;
    /* START STOP UNIT(LoEj=1) 的停止等待：flush worker 排空在途写后交付
       StopPending，应用回 AdoptStagingAck 时置 AdoptAckStatus 并 SetEvent。
       StopAckWaiting 只在 worker 等 ack 的窗口里为 1，迟到的 ack 不会改变状态。 */
    KEVENT AdoptAckEvent;
    volatile LONG AdoptAckStatus;
    volatile LONG StopAckWaiting;
} YUME_DISK, *PYUME_DISK;

/* 弹出等待期间新写一律失败：批量写入口与直写入口读同一个字段。 */
static __inline
BOOLEAN
DiskIsEjectPending(
    _In_ const PYUME_DISK Disk
)
{
    return Disk->EjectPending != 0;
}

/* Present / Removing 的派生读法：State 是唯一来源。 */
static __inline
BOOLEAN
DiskIsPresent(
    _In_ const PYUME_DISK Disk
)
{
    return Disk->State == YumeTargetReady;
}

static __inline
BOOLEAN
DiskIsRemoving(
    _In_ const PYUME_DISK Disk
)
{
    return Disk->State == YumeTargetRemoving ||
           Disk->State == YumeTargetAbandoned;
}

/* 零表示“不校验实例”，只用于 session close / bus reset 这类覆盖全部 target
   的路径。CreateDisk 之后实例号从 1 开始，所以 0 不会和真实实例冲突。 */
static __inline
UINT64
DiskSnapshotInstance(
    _In_ const PYUME_DISK Disk
)
{
    return (UINT64)InterlockedCompareExchange64(
        (volatile LONG64*)&Disk->Instance, 0, 0);
}

static __inline
BOOLEAN
DiskInstanceIsCurrent(
    _In_ const PYUME_DISK Disk,
    _In_ UINT64 Instance
)
{
    if (Instance == 0ull) {
        return TRUE;
    }

    return DiskSnapshotInstance(Disk) == Instance;
}

#define YUME_FLUSH_ALL_TARGETS 0xFFFFFFFFu

/* SYNCHRONIZE CACHE / SRB_FUNCTION_FLUSH 排队项：flush 要等该 target 已接收的
   写全部被应用 ack，不能在 HwStartIo 里阻塞，所以交给常驻 flush worker。
   Stop 为 TRUE 时是弹出请求（START STOP UNIT, LoEj=1）：同一 worker 先等
   在途写排空，再交付 StopPending 事件并等 AdoptStagingAck，最后完成 SRB。 */
typedef struct _YUME_FLUSH_REQUEST {
    LIST_ENTRY Link;
    PVOID Srb;
    ULONG TargetId;
    ULONG TimeoutMs;
    /* 入队时 NextEventId 的水位：只等这个编号之前的写被应用 ack，之后到达
       的写不会拖住本次 flush。批量写用 EventId，直接媒体写用 DirectSeq，
       两者来自同一个计数器。 */
    UINT64 WatermarkEventId;
    /* 入队时的 target 实例号：worker 异步交付 StopPending、清 EjectPending
       之前用它复查 target 是否已经被复用；DIRECT ACK 屏障也用它区分
       “这次 reset 保护的旧实例”和复用之后新实例的拷贝。 */
    UINT64 Instance;
    /* DIRECT ACK 屏障的写事件水位：只等 EventId 不大于该值的锁外拷贝。
       单 target reset 在 DirectWritePause++ 的同一个 WriteQueueLock 临界区里
       取这个水位，之后才摘除/结算；总线 reset 先暂停所有 target 再取一次
       全局水位。之后才被接受的写（EventId 更大）不会拖住本次等待。批量写
       和直接媒体写共用同一个 NextEventId。 */
    UINT64 CopyWatermark;
    BOOLEAN Stop;
    /* reset/abort 的 DIRECT ACK 拷贝屏障：flush worker 在 PASSIVE 上等该
       target 的旧实例拷贝结束，再完成 reset SRB。这段拷贝由驱动自己同步
       执行、有界，所以没有 deadline：完成方在请求离开 DirectCopyRequests
       时给出确定信号（事件）。只有 IRQL 不允许等待时按失败完成。 */
    BOOLEAN WaitDirectAckCopies;
} YUME_FLUSH_REQUEST, *PYUME_FLUSH_REQUEST;

/* One direct media SRB waiting for the per-disk PASSIVE_LEVEL media worker.
   The view is pageable, so it cannot be copied in HwStartIo. */
typedef struct _YUME_MEDIA_REQUEST {
    LIST_ENTRY Link;
    PSTORAGE_REQUEST_BLOCK Srb;
    UCHAR TargetId;
    BOOLEAN Write;
    /* worker 已经取走队头开始处理：reset/abort 只摘除还没开始的请求，
       已经开始的那笔由 worker 自己结算。由 Media.QueueLock 保护。 */
    BOOLEAN Started;
    /* reset 要求这笔已 Started 的请求停止：worker 在锁定页之后、真正拷贝
       之前于 CopyLock 内复查；置位时跳过拷贝，按 STATUS_CANCELLED 完成。
       reset 先置位再取 CopyLock，因此置位后 worker 不可能再开始新的拷贝。
       用 Interlocked 写、CopyLock 内 Interlocked 读，避免与 worker 的闸门
       检查之间出现可见性窗口。 */
    volatile LONG Aborted;
    UINT64 Instance;
    UINT64 Lba;
    ULONG DataLength;
    /* 写请求的单调序号，和 YUME_FLUSH_REQUEST.WatermarkEventId 来自同一个
       计数器；读请求为 0。由 Media.QueueLock 保护。 */
    UINT64 DirectSeq;
} YUME_MEDIA_REQUEST, *PYUME_MEDIA_REQUEST;

/* 生命周期作业。每 adapter 一个 PASSIVE worker 串行执行；提交方只入队，
   不等待。SRB 作业由 worker 在完成后 RequestComplete；非 SRB 调用方（下一轮
   HwUnitControl 那种 PASSIVE 上下文）用 Done 事件等自己的作业。
   YumeJobSystemRemove 留给 PnP 接线（下一轮）：目前只有 kind 和 Event
   字段，没有执行体和提交入口。 */
typedef enum _YUME_JOB_KIND {
    YumeJobCreate = 0,
    YumeJobRemove,
    YumeJobRemoveAll,
    YumeJobSystemRemove,
} YUME_JOB_KIND;

typedef struct _YUME_JOB {
    LIST_ENTRY Link;
    YUME_JOB_KIND Kind;
    UINT32 TargetId;
    /* SRB 作业：SRB 在挂起期间由 miniport 持有，数据缓冲一直有效，执行时
       直接从 Srb->DataBuffer 取 message，不做副本。worker 完成后调用
       StorPortNotification(RequestComplete) 并释放作业。 */
    PSTORAGE_REQUEST_BLOCK Srb;
    struct _DEVICE_CONTEXT* Extension;
    /* 系统移除要交付的事件（YumeJobSystemRemove 用）。 */
    YUMEDISK_DISK_EVENT Event;
    NTSTATUS Status;
    /* 非 SRB 调用方等这个；SRB 作业为 NULL。 */
    PKEVENT Done;
} YUME_JOB, *PYUME_JOB;

/* RunningJobKind 的“没有作业在执行”哨兵。作业 Kind 从 0 开始，不能借用。 */
#define YUME_JOB_NONE (-1)

/* 队列深度：并发作业数受同时挂起的生命周期 IOCTL 数限制（StorPort 的请求
   深度）。正常到不了这个上限；真到了说明有 bug，按资源不足拒绝。 */
#define YUME_JOB_MAX_QUEUE_DEPTH 64u

typedef struct _DEVICE_CONTEXT {
    KSPIN_LOCK SessionLock;
    /* Direct control endpoint handed over by YumeDiskKMDF, see
       YUMEDISK_CONTROL_ENDPOINT. Guarded by ControlEndpointLock. */
    KSPIN_LOCK ControlEndpointLock;
    UINT64 ControlCompletionRoutine;
    /* 会话关闭已经开始：新的直接端点提交一律拒绝，已有的 owner 由
       RemoveAllDisks(close) 完成。和 ControlCompletionRoutine 同锁保护。 */
    volatile LONG ControlEndpointClosing;
    ULONG MaxTargets;
    /* flush worker */
    KSPIN_LOCK FlushLock;
    LIST_ENTRY FlushList;
    KEVENT FlushEvent;
    /* 写队列进度事件：写请求离开 PendingWrites、直写请求离开媒体队列、
       或一次 DIRECT ACK 锁外拷贝结束时，结算点在持有的队列锁内 SetEvent。
       flush worker 等排空/拷贝归零时先清事件、再检查谓词、再按剩余预算
       等待，因此不会丢掉唤醒。事件只有 flush worker 一个等待者，清事件
       不会把别的等待者叫醒又吃掉。
       停止路径也 SetEvent 一次：正在等排空的 worker 要能被 FlushStop
       立刻唤醒，而不是等满本次预算。 */
    KEVENT FlushProgressEvent;
    /* 总线复位（HwResetBus）内联等 DIRECT ACK 拷贝时用自己的事件：它和
       flush worker 可能同时等同一批拷贝，各自清自己的事件，避免一方把
       另一方的唤醒清掉。两个事件都在拷贝请求离开 DirectCopyRequests 时置位。 */
    KEVENT DirectCopyResetEvent;
    HANDLE FlushThreadHandle;
    PVOID FlushThreadObject;
    volatile LONG FlushStop;
    /* 生命周期作业槽：JobLock 保护 JobList/JobCount，JobEvent 唤醒唯一的
       PASSIVE worker，JobStop 由 adapter 卸载置位。 */
    KSPIN_LOCK JobLock;
    LIST_ENTRY JobList;
    ULONG JobCount;
    KEVENT JobEvent;
    HANDLE JobThreadHandle;
    PVOID JobThreadObject;
    volatile LONG JobStop;
    /* 正在执行（已出队、还没执行完）的作业。出队时和清空时都在 JobLock
       内写，DiskJobSlotBusy 在同一把锁里读，所以“已出队”不再等于“已结束”。
       Kind == YUME_JOB_NONE 表示没有作业在跑；RemoveAll 覆盖所有 target，
       其余 Kind 只覆盖 RunningJobTarget。 */
    volatile LONG RunningJobKind;
    volatile LONG RunningJobTarget;
    UINT64 CurrentSessionId;
    volatile LONG64 NextEventId;
    YUME_DISK Disk[YUMEDISK_MAX_TARGETS];
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

/* 写队列的进度发生了变化（有写离开批量队列或媒体队列）。等待排空的
   一方先清事件再检查谓词，所以这里的 SetEvent 不会丢。 */
static __inline
VOID
DiskSignalFlushProgress(
    _In_ PDEVICE_CONTEXT Extension
)
{
    KeSetEvent(&Extension->FlushProgressEvent, IO_NO_INCREMENT, FALSE);
}

/* DIRECT ACK 锁外拷贝结束、请求离开 DirectCopyRequests。两个等待者各有
   自己的事件（flush worker 的屏障、HwResetBus 的内联等待），必须都叫醒。 */
static __inline
VOID
DiskSignalDirectCopyProgress(
    _In_ PDEVICE_CONTEXT Extension
)
{
    KeSetEvent(&Extension->FlushProgressEvent, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&Extension->DirectCopyResetEvent, IO_NO_INCREMENT, FALSE);
}
