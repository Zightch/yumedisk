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
       被应用的写（EventId 更大）不会算进上一次等待。 */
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
    BOOLEAN Present;
    /* Target 正在被宿主拆除：读写入口看到它就拒绝新请求。由 CreateDisk
       在复用 target 时清掉。 */
    volatile LONG Removing;
    /* 实例号：每次 CreateDisk 复用 target 时递增。按 TargetId 异步到达的
       结算、事件投递和弹出清理先在 InstanceLock 下取快照/复查；旧实例的
       迟到操作看到实例号已变，只完成自己持有的对象，不再改动新盘的队列
       和事件。 */
    KSPIN_LOCK InstanceLock;
    volatile LONG64 Instance;
    /* 生命周期忙标志：CreateDisk 与宿主的 RemoveDisk 互斥；系统移除
       （PnP SRB / HwUnitControl）处理期间它也保持占用。CreateDisk 遇到
       旧的移除还在进行时直接返回 STATUS_DEVICE_BUSY，不去等，避免在
       HwStartIo 里阻塞。 */
    volatile LONG LifecycleBusy;
    /* 系统已经枚举到这个实例（INQUIRY / PnP start）。CreateDisk 之后、系统
       第一次枚举之前的移除通知只能属于上一个实例：PnP 请求不带实例号，
       用这个标记把迟到的旧移除挡在新盘之外。由 InstanceLock 串行化递增，
       枚举/移除路径用 Interlocked 读写。 */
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
       target 的旧实例拷贝结束，再完成 reset SRB。超时就按失败完成，不把
       “还会改介质”的 reset 报成成功。 */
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
    HANDLE FlushThreadHandle;
    PVOID FlushThreadObject;
    volatile LONG FlushStop;
    UINT64 CurrentSessionId;
    volatile LONG64 NextEventId;
    YUME_DISK Disk[YUMEDISK_MAX_TARGETS];
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;
