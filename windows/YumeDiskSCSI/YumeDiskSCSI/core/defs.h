/*++
    YumeDiskSCSI - 内部类型与接口声明。

    模块边界（与 docs/tmp/2026-12-06-driver-mainline.md 对应）：
      core/state.c       每 target 状态表 + 转移函数（唯一写者）
      core/controller.c  控制器 worker：生命周期命令串行执行
      core/protocol.c    消息头 / IOCTL 缓冲 / 命令组合校验
      control/control.c  IOCTL 入口 + 直连端点
      queue/read|write   数据面：一个 I/O 对象，搬运方式作为属性
      queue/event        事件面
      queue/lifecycle    排空、flush、弹出、reset
      media              介质视图与每盘 PASSIVE 媒体 worker
      scsi               CDB 分发与 sense

    每 target 两块模块（状态与计数私有，只有模块自己写）：
      Data    queue/read|write：Running / Closing / Closed，读 / 写 / 排水 / 拷贝
      Media   media：Running / Stopping / Stopped，媒体队列 + 每盘 PASSIVE 线程
    事件面是会话级的（queue/event）：每会话一个挂起提交 + 一个定长记录队列。
    控制器只发命令（ResetLocked / Close / Stop）、收自己的 Terminated 位；
    拆除 = Lifecycle → REMOVING → 两个 Terminated 位到齐 → FinishRemove。

    生命周期作业：每 adapter 一条全局无界 FIFO（YD_JOB），单控制器线程串行
    执行；同一时刻只有一个当前作业，异步作业（拆除 / 弹出）留在当前位等完成，
    控制器不取下一个作业。

    锁（只允许这三把，互不嵌套）：
      TargetLock   每 target：状态表 + 模块的私有状态（同一把锁保护）
      AdapterLock  每 adapter：控制器作业队列 / 当前作业 / 会话事件通道 / 视图释放
      SessionLock  每 adapter：会话状态与端点代次

    地址约定（见 2026-12-07-driver-implementation-rules.md §5.1）：
      READ_BATCH/WRITE_BATCH/EVENT_SLOT 的 KernelVa 由 KMDF 填入，是批输出缓冲
      的系统映射。驱动会从 HwStartIo（DISPATCH、任意进程）往它写读槽 / 写槽 /
      结果头，因此它必须是任意上下文可访问的系统映射；这一条由 KMDF 侧保证，
      驱动不对它做 ProbeFor*，也不判断地址空间。
      直连端点 ack 里的 PayloadVa / SourceVa / MediaVa 可能是提交进程的用户地址，
      只在结算该 ack 的线程（PASSIVE）解引用，用 __try 收口。
--*/

#pragma once

#include <ntddk.h>
#include <storport.h>
#include <srbhelper.h>
#include <ntddscsi.h>
#include <ntddstor.h>

#include "../../../shared/yumedisk_proto.h"

#define YD_MESSAGE_BASE         ((ULONG)YUMEDISK_MESSAGE_BASE_SIZE)
#define YD_MAX_TARGETS          ((ULONG)YUMEDISK_MAX_TARGETS)       /* 255 */
#define YD_MAX_USABLE_TARGET    ((ULONG)YUMEDISK_MAX_USABLE_TARGET_ID) /* 254 */
#define YD_MAX_TRANSFER         (1024UL * 1024UL)
#define YD_PHYSICAL_BREAKS      0x200UL
#define YD_DIRECT_COPY_MAX      (1024UL * 1024UL)
#define YD_ROOT_PATH_ID         0UL
#define YD_ROOT_LUN             0UL

#define YD_FLUSH_BUDGET_MS      30000UL
#define YD_EJECT_DRAIN_MS       5000UL
#define YD_ADOPT_ACK_MS         3000UL

/* 临时诊断点：定位启动/停止卡死时打开；排查结束后连同 core/trace.c 一起删除。 */
#ifndef YD_TRACE
#define YD_TRACE                0
#endif

#define YD_READ_IDLE_FLAG       YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE

/* 每 target 的拆除完成位：控制器一次取走。事件面是会话级的，不参与拆除，
   所以这里只剩数据与媒体两位（bit 1 曾经是事件面，保留为空洞）。
   弹出应答不走事件位，由 flush worker 直接等 EjectAckEvent。 */
#define YD_EVT_DATA_TERMINATED  0x0000000000000001ULL
#define YD_EVT_MEDIA_TERMINATED 0x0000000000000004ULL
#define YD_EVT_ALL_TERMINATED   (YD_EVT_DATA_TERMINATED | \
                                 YD_EVT_MEDIA_TERMINATED)

/* 每 target 最多一条 TargetRemoved + 一条 StopPending 未交付，队列定长。 */
#define YD_EVENT_RECORD_MAX     (YD_MAX_TARGETS * 2U)
#define YD_JOB_TARGET_WORDS     ((YD_MAX_TARGETS + 63U) / 64U)

#define YD_TAG_JOB              'JdsY'
#define YD_TAG_READ             'RdsY'
#define YD_TAG_FRAG             'FdsY'
#define YD_TAG_WRITE            'WdsY'
#define YD_TAG_RBATCH           'CdsY'
#define YD_TAG_WBATCH           'BdsY'
#define YD_TAG_MEDIA            'EdsY'
#define YD_TAG_BITMAP           'PdsY'
#define YD_TAG_VIEW             'VdsY'

typedef struct _YD_ADAPTER YD_ADAPTER;
typedef struct _YD_TARGET YD_TARGET;

typedef enum _YD_LIFECYCLE {
    YdLifecycleEmpty = 0,
    YdLifecycleCreating,      /* 保留；建盘受理是 Empty -> Ready 的一次提交 */
    YdLifecycleReady,
    YdLifecycleRemoving
} YD_LIFECYCLE;

typedef struct _YD_VIEW {
    ULONG64 Base;
    ULONG64 Size;
} YD_VIEW;

/* ------------------------------------------------------------------ */
/* 读：一个 READ SRB 按 ReadSplitBytes 拆成 fragment，每个 fragment 一个 EventId */
/* ------------------------------------------------------------------ */

typedef struct _YD_READ_JOB YD_READ_JOB;

typedef struct _YD_READ_FRAGMENT {
    LIST_ENTRY Link;            /* 在 Target->Data.PendingReadList 里 */
    YD_READ_JOB *Owner;
    ULONG64 EventId;
    ULONG64 Lba;
    ULONG BlockCount;
    ULONG DataLength;
    ULONG ByteOffset;           /* 相对原始 SRB DataBuffer */
    BOOLEAN Issued;             /* 已经填进某个读批槽 */
    BOOLEAN Settled;            /* 已经结算（ack / 兄弟失败 / 清扫） */
} YD_READ_FRAGMENT;

struct _YD_READ_JOB {
    YD_TARGET *Target;
    PSTORAGE_REQUEST_BLOCK Srb;
    ULONG FragmentCount;
    ULONG64 Outstanding;        /* 尚未结算的 fragment 数 */
    ULONG Copies;               /* 锁外正在把载荷写进 SRB 缓冲的 ack 数 */
    NTSTATUS FirstStatus;
    BOOLEAN Done;
    LIST_ENTRY DoneLink;        /* 结算完成、等待锁外完成 SRB */
    YD_READ_FRAGMENT Fragments[1];
};

/* ------------------------------------------------------------------ */
/* 读批：应用投出的输出缓冲                                                  */
/* ------------------------------------------------------------------ */

typedef struct _YD_READ_BATCH {
    LIST_ENTRY Link;            /* 在 Target->Data.PostedReadBatches 里 */
    YD_TARGET *Target;
    ULONG64 BatchId;            /* TxId，SlotCount>0 时非 0 */
    ULONG64 ResultVa;           /* Header.KernelVa */
    ULONG Capacity;
    ULONG SlotCount;
    ULONG NextSlot;
    ULONG GroupId;
    UINT64 CompletionContext;
    UINT64 Token;
    UINT64 CompletionRoutine;

    /* 结算快照：retire 时在锁内写好，完成在锁外。 */
    BOOLEAN Retired;
    BOOLEAN ResultIdle;
    ULONG ResultEventCount;
    ULONG ResultPending;
    NTSTATUS ResultStatus;
    ULONG AckFailureCount;
    NTSTATUS AckFailureStatus;
    UINT64 AckGoneBitmap;       /* bit i: request ack i's event is gone */
} YD_READ_BATCH;

/* ------------------------------------------------------------------ */
/* 写：一个 WRITE SRB 一个 EventId，按槽容量切成 seq fragment               */
/* ------------------------------------------------------------------ */

typedef struct _YD_WRITE_JOB {
    LIST_ENTRY Link;            /* 在 Target->Data.PendingWriteList 里；Queued 为真时有效 */
    YD_TARGET *Target;
    PSTORAGE_REQUEST_BLOCK Srb;
    ULONG64 EventId;
    ULONG64 Lba;
    ULONG TotalBytes;
    ULONG PayloadBytes;         /* 每片字节数；首次填槽时确定 */
    ULONG TotalSeq;             /* 0 表示尚未切片 */
    ULONG NextIssueSeq;
    ULONG AckedCount;
    ULONG DrainFragments;       /* 锁外正在把 payload 写进批缓冲的片段数 */
    ULONG DirectCopiesPending;  /* 锁外正在做的 DIRECT ack 拷贝数 */
    ULONG64 FillBatchId;        /* 正在填充的批：一片没填完前保持同一批 */
    PUCHAR AckBitmap;
    ULONG AckBits;
    NTSTATUS FinalStatus;
    BOOLEAN Queued;
    BOOLEAN Completed;          /* 完成权已经有人认领 */
    LIST_ENTRY DoneLink;
} YD_WRITE_JOB;

typedef struct _YD_WRITE_BATCH {
    LIST_ENTRY Link;            /* 在 Target->Data.PostedWriteBatches 里 */
    YD_TARGET *Target;
    ULONG64 BatchId;
    ULONG64 ResultVa;
    ULONG Capacity;
    ULONG SlotCount;
    ULONG SlotCapacity;
    ULONG PayloadCapacity;      /* SlotCapacity - 48，向下取整到扇区 */
    ULONG NextSlot;
    ULONG PendingAtFull;        /* 批填满那一刻的写请求积压，用于 AIMD 回升 */
    ULONG InFlight;             /* 锁外正在写 payload 的片段数 */
    ULONG GroupId;
    UINT64 CompletionContext;
    UINT64 Token;
    UINT64 CompletionRoutine;
    BOOLEAN FlushRequested;
    BOOLEAN CancelRequested;

    /* 结算快照：retire 时在锁内写好，完成在锁外。 */
    BOOLEAN Retired;
    ULONG ResultFilled;
    ULONG ResultPending;
    NTSTATUS ResultStatus;
    ULONG AckFailureCount;
    NTSTATUS AckFailureStatus;
    UINT64 AckGoneBitmap;       /* bit i: request ack i's event is gone */
} YD_WRITE_BATCH;

/* ------------------------------------------------------------------ */
/* 会话级事件通道（C1）                                                  */
/*                                                                     */
/* 每会话一个挂起提交 + 一个定长记录队列。记录按 FIFO 交付：交付把 16 字节 */
/* YUMEDISK_DISK_EVENT 写进提交的 KernelVa，完成该提交；提交的完成回调在  */
/* 锁外调用。记录队列按“每 target 最多一条 TargetRemoved + 一条          */
/* StopPending”定长，正常路径不可能满。                                   */
/* ------------------------------------------------------------------ */

typedef struct _YD_EVENT_RECORD {
    ULONG Kind;                 /* YUMEDISK_DISK_EVENT_KIND */
    ULONG Flags;                /* StopPending: attempt；TargetRemoved: 0 */
    NTSTATUS Status;
    ULONG TargetId;
} YD_EVENT_RECORD;

typedef struct _YD_EVENT_SUBMISSION {
    BOOLEAN Pending;
    ULONG64 KernelVa;
    ULONG Capacity;
    UINT64 CompletionContext;
    UINT64 Token;
    UINT64 CompletionRoutine;
} YD_EVENT_SUBMISSION;

typedef struct _YD_EVENT_CHANNEL {
    YD_EVENT_SUBMISSION Submission;

    YD_EVENT_RECORD Records[YD_EVENT_RECORD_MAX];   /* 定长环形队列 */
    ULONG Head;
    ULONG Count;

    /* 记录队列满时按会话故障处理：后续提交当场以 DEVICE_NOT_CONNECTED 完成。 */
    BOOLEAN Faulted;

    /* 会话已关：通道只接受关闭，记录一律丢弃；下一次 attach 复位。 */
    BOOLEAN Closed;

    /* 最近一次写进提交的 TargetRemoved；下一次提交就是它的消费确认。 */
    BOOLEAN LastRemovedValid;
    ULONG LastRemovedTarget;

    /* 该系统移除记录已经投递（或已入队），但还没被下一次提交确认。
       Create 的前置条件看这一位。 */
    BOOLEAN TargetRemovedPending[YD_MAX_TARGETS];
} YD_EVENT_CHANNEL;

/* ------------------------------------------------------------------ */
/* 介质直通                                                             */
/* ------------------------------------------------------------------ */

typedef struct _YD_MEDIA_REQUEST {
    LIST_ENTRY Link;            /* 在 Target->Media.Queue 里，Started 前有效 */
    PSTORAGE_REQUEST_BLOCK Srb;
    ULONG64 DirectSeq;
    ULONG64 Offset;
    ULONG Length;
    BOOLEAN IsWrite;
    BOOLEAN Started;
    BOOLEAN Aborted;
} YD_MEDIA_REQUEST;

/* ------------------------------------------------------------------ */
/* 生命周期命令 / 控制器邮箱                                              */
/* ------------------------------------------------------------------ */

typedef enum _YD_JOB_KIND {
    YdJobCreate = 0,
    YdJobRemove,
    YdJobRemoveAll,
    YdJobSystemRemove,
    YdJobEject                 /* 系统安全弹出（START STOP UNIT, LoEj=1） */
} YD_JOB_KIND;

typedef struct _YD_JOB YD_JOB;

/* 队列单元就是一个作业：每 adapter 一条全局 FIFO，控制器一次只执行一个。
   异步作业（拆除等 Terminated、弹出等应用 ack）保持为“当前作业”。 */
typedef struct _YD_JOB {
    LIST_ENTRY Link;            /* Adapter->JobList */
    YD_JOB_KIND Kind;
    ULONG TargetId;             /* RemoveAll 为 YD_ALL_TARGETS */
    ULONG64 SessionId;          /* 提交时的会话号；关闭清扫作业豁免 */
    BOOLEAN CloseSession;
    BOOLEAN WaitForCompletion;
    BOOLEAN Ioctl;              /* SRB 是 IOCTL_SCSI_MINIPORT 请求，完成时要写响应头 */
    YUMEDISK_CREATE_DISK Create;
    PSTORAGE_REQUEST_BLOCK Srb;
    KEVENT DoneEvent;
    NTSTATUS Result;

    /* 异步推进：只有控制器线程写，EjectDone 由 flush worker 置位后唤醒控制器。 */
    BOOLEAN Started;            /* 当前作业已经开始执行（拆除 / 弹出用） */
    ULONG Attempt;              /* 弹出：adapter 内的尝试号 */
    ULONG64 Watermark;          /* 弹出：受理时的写水位 */
    BOOLEAN NoFlush;            /* 弹出：IMMED / NO_FLUSH，不排空不接管 */
    volatile LONG EjectDone;    /* flush worker 完成第二段 */
    ULONG64 PendingTargets[YD_JOB_TARGET_WORDS];  /* 还在等 Terminated 的 target 位图 */
} YD_JOB;

typedef enum _YD_FLUSH_KIND {
    YdFlushKindFlush = 0,       /* SYNCHRONIZE CACHE / SRB_FUNCTION_FLUSH */
    YdFlushKindEject            /* START STOP UNIT(LoEj=1) */
} YD_FLUSH_KIND;

typedef struct _YD_FLUSH_JOB {
    LIST_ENTRY Link;
    YD_FLUSH_KIND Kind;
    ULONG TargetId;             /* 0..254，或 YD_ALL_TARGETS */
    ULONG Targets[8];           /* target 位图：flush 覆盖 / reset barrier 覆盖 */
    PSTORAGE_REQUEST_BLOCK Srb; /* flush / barrier 自己的 SRB；弹出没有 SRB */
    ULONG64 Watermark[YD_MAX_TARGETS];
    ULONG Attempt;              /* 弹出：控制器分配的尝试号 */
    ULONG64 EjectWatermark;     /* 弹出：受理时取好的写水位 */
    YD_JOB *Owner;              /* 弹出：生命周期作业；完成时由本 worker 结算 */
} YD_FLUSH_JOB;

#define YD_ALL_TARGETS 0xffffffffUL

/* ------------------------------------------------------------------ */
/* 每 target 的三个模块：状态与计数是模块私有的，只有模块自己写。            */
/* 控制器只发命令（ResetLocked / Close / Stop）、收自己的 Terminated 位。    */
/* ------------------------------------------------------------------ */

typedef enum _YD_MODULE_STATE {
    YdModuleRunning = 0,
    YdModuleClosing,
    YdModuleClosed
} YD_MODULE_STATE;

typedef enum _YD_MEDIA_STATE {
    YdMediaRunning = 0,
    YdMediaStopping,
    YdMediaStopped
} YD_MEDIA_STATE;

/* 数据面：读 / 写 / DIRECT 拷贝 / 排水片段。 */
typedef struct _YD_DATA_MODULE {
    YD_MODULE_STATE State;
    ULONG Reads;                /* 未结算的读 fragment 数 */
    ULONG UnissuedReads;        /* 其中还没有槽的 */
    ULONG Writes;               /* 还在 PendingWriteList 里的写请求数 */
    ULONG Drains;               /* 锁外正在写 payload 的排水片段数 */
    ULONG Copies;               /* 锁外 DIRECT ack 拷贝数 */
    ULONG ReadGroupCursor;      /* 读批按 GroupId 轮转的游标 */

    LIST_ENTRY PostedReadBatches;
    LIST_ENTRY PendingReadList;
    LIST_ENTRY PostedWriteBatches;
    LIST_ENTRY PendingWriteList;
} YD_DATA_MODULE;

/* 媒体：每盘一个 PASSIVE 线程 + 媒体队列 + 视图（映射/解映射归本模块）。 */
typedef struct _YD_MEDIA_MODULE {
    YD_MEDIA_STATE State;
    ULONG Pending;              /* 媒体 worker 持有的请求数 */

    LIST_ENTRY Queue;
    KEVENT Wake;
    KEVENT Exit;                /* worker 退出前置位；adapter 卸载用它收位 */
    BOOLEAN WorkerReady;        /* 准入闸门：worker 在跑且接受新请求 */
    BOOLEAN WorkerLive;         /* 线程存在（可能正在停止） */
    NTSTATUS CloseStatus;       /* BeginClose 记录：剩余请求按它完成 */
    YD_VIEW View;               /* 建盘映射的 section 视图，worker 退出前自己解映射 */
} YD_MEDIA_MODULE;

/* ------------------------------------------------------------------ */
/* target 状态表（同一把 TargetLock 保护）+ 三块模块私有状态                 */
/* ------------------------------------------------------------------ */

struct _YD_TARGET {
    YD_ADAPTER *Adapter;
    ULONG Index;
    KSPIN_LOCK Lock;            /* TargetLock */

    /* --- 状态表：只放对外事实 --- */
    YD_LIFECYCLE Lifecycle;
    BOOLEAN Configured;
    BOOLEAN ReadOnly;
    BOOLEAN SystemConfirmed;
    BOOLEAN UaPending;
    BOOLEAN EjectPending;
    ULONG SectorSize;
    ULONG ReadSplitBytes;
    ULONG64 SectorCount;

    /* --- 弹出应答握手（状态表的一部分：attempt 与等待方） --- */
    ULONG StopAttempt;          /* adapter 生命周期内单调递增，不随建盘/拆除归零 */
    BOOLEAN StopAckWaiting;
    NTSTATUS StopAckStatus;
    KEVENT EjectAckEvent;

    /* Highest EventId issued for each channel on this target. An ack for an
       id at or below the water mark that no longer resolves means the event
       existed and is gone (cancelled/removed); above the mark it was never
       issued. EventIds are adapter-global and monotonic; the mark only moves
       forward. */
    UINT64 WriteEventHighWater;
    UINT64 ReadEventHighWater;

    /* --- 两块模块的私有状态 --- */
    YD_DATA_MODULE Data;
    YD_MEDIA_MODULE Media;
};

/* ------------------------------------------------------------------ */
/* adapter                                                             */
/* ------------------------------------------------------------------ */

struct _YD_ADAPTER {
    BOOLEAN Initialized;
    PVOID StorPortHandle;       /* HwDeviceExtension */
    KSPIN_LOCK AdapterLock;     /* 控制器作业队列 / 当前作业 / 事件通道 / 视图释放链 */
    KSPIN_LOCK SessionLock;     /* 会话状态与端点 */

    /* 控制器：一条全局无界 FIFO + 当前作业（AdapterLock 保护） */
    LIST_ENTRY JobList;
    YD_JOB *CurrentJob;
    ULONG64 TargetEvents[YD_MAX_TARGETS];
    /* 控制器自己的记录：每个 target 已报过哪些 Terminated（只有控制器线程写） */
    ULONG64 TargetTerminated[YD_MAX_TARGETS];
    KEVENT ControllerWake;
    KEVENT ControllerExit;
    PETHREAD ControllerThread;
    volatile LONG Stop;
    /* 提交与停止的交错：置 Stop 后等正在入队的提交退出，再排空队列。 */
    KEVENT SubmitsIdle;
    volatile LONG SubmitsInFlight;

    /* flush / 弹出 / reset 屏障 worker */
    LIST_ENTRY FlushList;
    KEVENT FlushWake;
    KEVENT FlushExit;
    KEVENT FlushProgress;
    PETHREAD FlushThread;
    volatile LONG FlushStop;

    /* 会话 */
    ULONG64 CurrentSessionId;
    BOOLEAN EndpointAttached;
    BOOLEAN EndpointClosing;
    UINT64 CompletionRoutine;

    /* 会话级事件通道（AdapterLock 保护） */
    YD_EVENT_CHANNEL EventChannel;

    volatile LONG64 NextEventId;

    YD_TARGET Targets[YD_MAX_TARGETS];
};

/* ------------------------------------------------------------------ */
/* core/memory.c                                                       */
/* ------------------------------------------------------------------ */

PVOID YdAlloc(SIZE_T Bytes, ULONG Tag);
VOID YdFree(PVOID Ptr);

/* ------------------------------------------------------------------ */
/* core/trace.c —— 临时诊断点                                           */
/* ------------------------------------------------------------------ */

#if YD_TRACE

VOID YdTraceInit(VOID);
VOID YdTraceStop(VOID);
VOID YdTracePoint(_In_z_ const char *Site, _In_ ULONG_PTR Arg0, _In_ ULONG_PTR Arg1);

#define YD_TRACE_INIT()              YdTraceInit()
#define YD_TRACE_STOP()              YdTraceStop()
#define YD_TRACE_ON(site)            YdTracePoint((site), 0, 0)
#define YD_TRACE_ARG(site, a)        YdTracePoint((site), (ULONG_PTR)(a), 0)
#define YD_TRACE_ARG2(site, a, b)    YdTracePoint((site), (ULONG_PTR)(a), (ULONG_PTR)(b))

#else

#define YD_TRACE_INIT()
#define YD_TRACE_STOP()
#define YD_TRACE_ON(site)
#define YD_TRACE_ARG(site, a)
#define YD_TRACE_ARG2(site, a, b)

#endif

/* ------------------------------------------------------------------ */
/* core/state.c —— 转移函数（只有控制器 / 控制器的执行体调用）             */
/* ------------------------------------------------------------------ */

NTSTATUS YdStateCommitCreate(
    _Inout_ YD_TARGET *Target,
    _In_ const YUMEDISK_CREATE_DISK *Create,
    _In_ ULONG64 MediaBase,
    _In_ ULONG64 MediaSize);

BOOLEAN YdStateBeginRemove(_Inout_ YD_TARGET *Target);
BOOLEAN YdStateFinishRemove(_Inout_ YD_TARGET *Target);
BOOLEAN YdStateIsEmpty(_In_ YD_TARGET *Target);
BOOLEAN YdStateIsPresent(_In_ YD_TARGET *Target);
BOOLEAN YdStateIsRemoving(_In_ YD_TARGET *Target);
BOOLEAN YdStateEjectPending(_In_ YD_TARGET *Target);
YD_LIFECYCLE YdStateGetLifecycle(_In_ YD_TARGET *Target);

typedef struct _YD_GEOMETRY {
    ULONG SectorSize;
    ULONG ReadSplitBytes;
    ULONG64 SectorCount;
    BOOLEAN ReadOnly;
    BOOLEAN Present;
} YD_GEOMETRY;

VOID YdStateGetGeometry(_In_ YD_TARGET *Target, _Out_ YD_GEOMETRY *Geometry);
VOID YdStateSetSystemConfirmed(_Inout_ YD_TARGET *Target);
BOOLEAN YdStateNotifyDataChanged(_Inout_ YD_TARGET *Target);
BOOLEAN YdStateConsumeUa(_Inout_ YD_TARGET *Target);
VOID YdStateBeginEject(_Inout_ YD_TARGET *Target, _Out_ ULONG *Attempt,
                       _Out_ ULONG64 *Watermark);
BOOLEAN YdStateBeginEjectAnswerWait(_Inout_ YD_TARGET *Target, _In_ ULONG Attempt);
BOOLEAN YdStateAcceptEjectAnswer(_Inout_ YD_TARGET *Target, _In_ ULONG Attempt,
                                 _In_ NTSTATUS Status);
NTSTATUS YdStateEjectAnswerStatus(_In_ YD_TARGET *Target);
VOID YdStateFinishEject(_Inout_ YD_TARGET *Target, _In_ BOOLEAN Success);

/* 聚合信号（mainline §13）：计数变化后重算聚合，等方只等这一个信号。 */
VOID YdStateSignalProgress(_Inout_ YD_TARGET *Target);
VOID YdStateSignalProgressLocked(_Inout_ YD_TARGET *Target);

/* ------------------------------------------------------------------ */
/* core/controller.c                                                   */
/* ------------------------------------------------------------------ */

NTSTATUS YdControllerStart(_Inout_ YD_ADAPTER *Adapter);
VOID YdControllerStop(_Inout_ YD_ADAPTER *Adapter);
NTSTATUS YdControllerSubmitJob(_Inout_ YD_ADAPTER *Adapter, _In_ YD_JOB *Job);
/* 系统侧受理（PnP 移除 / 安全弹出）：只有队列完全空闲才入队，否则
   STATUS_DEVICE_BUSY（由端口重试）。应用侧的建删走 SubmitJob，一律排队。 */
NTSTATUS YdControllerSubmitIfIdle(_Inout_ YD_ADAPTER *Adapter, _In_ YD_JOB *Job);
BOOLEAN YdControllerQueueBusy(_Inout_ YD_ADAPTER *Adapter);
YD_JOB *YdJobAllocate(_Inout_ YD_ADAPTER *Adapter);
VOID YdJobFree(_Inout_ YD_ADAPTER *Adapter, _Inout_ YD_JOB *Job);
VOID YdControllerNotify(_Inout_ YD_ADAPTER *Adapter, _In_ ULONG TargetId, _In_ ULONG64 Bits);
VOID YdControllerKickQueue(_Inout_ YD_ADAPTER *Adapter);

/* ------------------------------------------------------------------ */
/* queue/lifecycle/pending.c —— 数据面模块的生命周期                        */
/* 计数与状态只由本模块（read/read.c、read/batch.c、write/*.c）写。          */
/* ------------------------------------------------------------------ */

VOID YdDataInit(_Inout_ YD_TARGET *Target);          /* 适配器初始化，无并发 */
VOID YdDataResetLocked(_Inout_ YD_TARGET *Target);   /* 建盘提交时由状态表在锁内调用 */
VOID YdDataClose(_Inout_ YD_TARGET *Target, _In_ NTSTATUS Status);
VOID YdDataMaybeTerminate(_Inout_ YD_TARGET *Target); /* 模块内：结算点报告清空 */
VOID YdDataSweepTarget(_Inout_ YD_TARGET *Target, _In_ NTSTATUS Status);
VOID YdDataSweepAll(_Inout_ YD_ADAPTER *Adapter, _In_ NTSTATUS Status);
BOOLEAN YdDataIdle(_In_ YD_TARGET *Target);          /* Drains / Copies 归零 */
BOOLEAN YdDataFlushDrained(_In_ YD_TARGET *Target, _In_ ULONG64 Watermark);

/* ------------------------------------------------------------------ */
/* queue/lifecycle/flush.c                                             */
/* ------------------------------------------------------------------ */

NTSTATUS YdFlushStart(_Inout_ YD_ADAPTER *Adapter);
VOID YdFlushStop(_Inout_ YD_ADAPTER *Adapter);
NTSTATUS YdFlushSubmit(_Inout_ YD_ADAPTER *Adapter, _In_ YD_FLUSH_JOB *Job);
YD_FLUSH_JOB *YdFlushJobAllocate(_Inout_ YD_ADAPTER *Adapter);
VOID YdFlushJobFree(_Inout_ YD_ADAPTER *Adapter, _Inout_ YD_FLUSH_JOB *Job);
VOID YdFlushSignalProgress(_Inout_ YD_ADAPTER *Adapter);
BOOLEAN YdFlushCopiesDrained(_Inout_ YD_ADAPTER *Adapter, _In_ const ULONG *Set);

/* ------------------------------------------------------------------ */
/* queue/read/read.c + queue/read/batch.c                              */
/* ------------------------------------------------------------------ */

BOOLEAN YdReadQueue(_Inout_ YD_TARGET *Target, _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
                    _In_ ULONG64 Lba);
NTSTATUS YdReadBatchSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ UINT64 CompletionRoutine);
BOOLEAN YdReadCancelBatch(_Inout_ YD_TARGET *Target, _In_ ULONG64 BatchId, _In_ NTSTATUS Status);
BOOLEAN YdReadFillLocked(_Inout_ YD_TARGET *Target, _Inout_ PLIST_ENTRY Completed);
VOID YdReadCompleteRetired(_Inout_ PLIST_ENTRY Completed);
VOID YdReadCompleteJobs(_Inout_ PLIST_ENTRY Completed);
VOID YdReadFailJob(_Inout_ YD_TARGET *Target, _Inout_ YD_READ_JOB *Job, _In_ NTSTATUS Status);

/* ------------------------------------------------------------------ */
/* queue/write/write.c + write/batch.c + write/ack.c                   */
/* ------------------------------------------------------------------ */

BOOLEAN YdWriteQueue(_Inout_ YD_TARGET *Target, _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
                     _In_ ULONG64 Lba);
BOOLEAN YdWriteCancelBatch(_Inout_ YD_TARGET *Target, _In_ ULONG64 BatchId, _In_ NTSTATUS Status);
VOID YdWriteDrain(_Inout_ YD_TARGET *Target, _Inout_ PLIST_ENTRY DoneBatches,
                  _Inout_ PLIST_ENTRY DoneJobs);
VOID YdWriteCompleteBatches(_Inout_ PLIST_ENTRY Done);
VOID YdWriteCompleteJobs(_Inout_ PLIST_ENTRY Done);
VOID YdWriteCompleteJob(_Inout_ YD_WRITE_JOB *Job);
VOID YdWriteMaybeCompleteLocked(_Inout_ YD_TARGET *Target, _Inout_ YD_WRITE_JOB *Job,
                                _Inout_ PLIST_ENTRY DoneJobs);
VOID YdWriteSweepLocked(_Inout_ YD_TARGET *Target, _In_ NTSTATUS Status,
                        _Inout_ PLIST_ENTRY DoneBatches, _Inout_ PLIST_ENTRY DoneJobs);
BOOLEAN YdWriteBatchCancelLocked(_Inout_ YD_TARGET *Target, _In_ ULONG64 BatchId,
                                 _In_ NTSTATUS Status, _Inout_ PLIST_ENTRY DoneBatches);
NTSTATUS YdWriteBatchSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ UINT64 CompletionRoutine);


/* ------------------------------------------------------------------ */
/* queue/event/event.c —— 会话级事件通道                                 */
/* ------------------------------------------------------------------ */

NTSTATUS YdEventSubmitSlot(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ UINT64 CompletionRoutine);
VOID YdEventInitChannel(_Inout_ YD_ADAPTER *Adapter);   /* 适配器初始化，无并发 */
VOID YdEventCloseChannel(_Inout_ YD_ADAPTER *Adapter, _In_ NTSTATUS Status);
VOID YdEventPostTargetRemoved(_Inout_ YD_ADAPTER *Adapter, _In_ ULONG TargetId);
VOID YdEventPostStopPending(_Inout_ YD_ADAPTER *Adapter, _In_ ULONG TargetId,
                            _In_ ULONG Attempt);
VOID YdEventWithdrawStopPending(_Inout_ YD_ADAPTER *Adapter, _In_ ULONG TargetId,
                                _In_ ULONG Attempt);
BOOLEAN YdEventTargetRemovedPending(_In_ YD_ADAPTER *Adapter, _In_ ULONG TargetId);

/* ------------------------------------------------------------------ */
/* media/media.c                                                       */
/* ------------------------------------------------------------------ */

NTSTATUS YdMediaMapView(_Inout_ YD_TARGET *Target, _In_ PVOID Section,
                        _In_ ULONG64 Size, _Out_ YD_VIEW *View);
VOID YdMediaUnmapView(_Inout_ YD_TARGET *Target, _Inout_ YD_VIEW *View);
VOID YdMediaSetViewLocked(_Inout_ YD_TARGET *Target, _In_ ULONG64 Base, _In_ ULONG64 Size);
NTSTATUS YdMediaStartWorker(_Inout_ YD_TARGET *Target);
VOID YdMediaInit(_Inout_ YD_TARGET *Target);         /* 适配器初始化，无并发 */
VOID YdMediaResetLocked(_Inout_ YD_TARGET *Target);  /* 建盘提交时由状态表在锁内调用 */
VOID YdMediaBeginClose(_Inout_ YD_TARGET *Target, _In_ NTSTATUS CloseStatus);
VOID YdMediaStop(_Inout_ YD_TARGET *Target);         /* adapter 卸载：BeginClose + 收位 */
VOID YdMediaCancelUnstarted(_Inout_ YD_TARGET *Target);
BOOLEAN YdMediaIdle(_In_ YD_TARGET *Target);
BOOLEAN YdMediaFlushDrained(_In_ YD_TARGET *Target, _In_ ULONG64 Watermark);
BOOLEAN YdMediaTryServe(
    _Inout_ YD_TARGET *Target,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG64 Offset,
    _In_ ULONG Length,
    _In_ BOOLEAN IsWrite);

/* ------------------------------------------------------------------ */
/* scsi/scsi.c + commands.c + sense.c                                  */
/* ------------------------------------------------------------------ */

BOOLEAN YdScsiStartIo(_Inout_ YD_ADAPTER *Adapter, _Inout_ PSTORAGE_REQUEST_BLOCK Srb);
BOOLEAN YdHandleCdb(_Inout_ YD_TARGET *Target, _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
                    _In_ const UCHAR *Cdb, _In_ ULONG CdbLength);
VOID YdSrbComplete(_Inout_ YD_ADAPTER *Adapter, _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
                   _In_ NTSTATUS Status);
VOID YdSrbSetStatus(_Inout_ PSTORAGE_REQUEST_BLOCK Srb, _In_ NTSTATUS Status);
VOID YdSrbNotifyComplete(_Inout_ YD_ADAPTER *Adapter, _Inout_ PSTORAGE_REQUEST_BLOCK Srb);
VOID YdSrbSetSense(_Inout_ PSTORAGE_REQUEST_BLOCK Srb, _In_ NTSTATUS Status);
VOID YdSrbCompleteMapped(_Inout_ YD_ADAPTER *Adapter, _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
                         _In_ NTSTATUS Status);
VOID YdSrbFailSense(_Inout_ PSTORAGE_REQUEST_BLOCK Srb, _In_ UCHAR SrbStatus,
                    _In_ UCHAR SenseKey, _In_ UCHAR Asc, _In_ UCHAR Ascq);

/* ------------------------------------------------------------------ */
/* adapter/adapter.c                                                   */
/* ------------------------------------------------------------------ */

NTSTATUS YdAdapterStart(_Inout_ YD_ADAPTER *Adapter, _In_ PVOID StorPortHandle);
VOID YdAdapterStop(_Inout_ YD_ADAPTER *Adapter);
VOID YdAdapterBusChange(_Inout_ YD_ADAPTER *Adapter, _In_ ULONG TargetId);
BOOLEAN YdAdapterPnp(_Inout_ YD_ADAPTER *Adapter, _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
                     _In_ BOOLEAN UnitRequest, _In_ ULONG TargetId);
SCSI_UNIT_CONTROL_STATUS YdAdapterUnitControl(
    _Inout_ YD_ADAPTER *Adapter, _In_ SCSI_UNIT_CONTROL_TYPE ControlType, _In_ PVOID Parameters);
SCSI_ADAPTER_CONTROL_STATUS YdAdapterAdapterControl(
    _Inout_ YD_ADAPTER *Adapter, _In_ SCSI_ADAPTER_CONTROL_TYPE ControlType, _In_ PVOID Parameters);
NTSTATUS YdAdapterSystemRemove(_Inout_ YD_ADAPTER *Adapter, _In_ ULONG TargetId, _In_ BOOLEAN Surprise);

/* ------------------------------------------------------------------ */
/* control/control.c                                                   */
/* ------------------------------------------------------------------ */

BOOLEAN YdControlIoctl(_Inout_ YD_ADAPTER *Adapter, _Inout_ PSTORAGE_REQUEST_BLOCK Srb);
VOID YdControlCompleteJob(_Inout_ YD_ADAPTER *Adapter, _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
                          _In_ NTSTATUS Status);
LONG YdControlSubmit(
    _In_ UINT64 MiniportContext,
    _In_ UINT64 CompletionContext,
    _In_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 Token);

/* ------------------------------------------------------------------ */
/* core/protocol.c                                                     */
/* ------------------------------------------------------------------ */

NTSTATUS YdValidateHeader(
    _In_reads_bytes_(Length) PYUMEDISK_MESSAGE Message,
    _In_ ULONG Length,
    _Out_ PULONG PayloadLength);

NTSTATUS YdSessionCheck(_Inout_ YD_ADAPTER *Adapter, _In_ ULONG64 SessionId);
BOOLEAN YdSessionIsCurrent(_Inout_ YD_ADAPTER *Adapter, _In_ ULONG64 SessionId);
VOID YdSessionClaim(_Inout_ YD_ADAPTER *Adapter, _In_ ULONG64 SessionId);
VOID YdSessionBeginClose(_Inout_ YD_ADAPTER *Adapter);
NTSTATUS YdEndpointCheck(_Inout_ YD_ADAPTER *Adapter, _In_ BOOLEAN ClosingCommand);
NTSTATUS YdEndpointReady(_Inout_ YD_ADAPTER *Adapter);
BOOLEAN YdEndpointGetRoutine(_Inout_ YD_ADAPTER *Adapter, _Out_ UINT64 *Routine);

BOOLEAN YdSrbGetAddress(_In_ PSTORAGE_REQUEST_BLOCK Srb, _Out_ PULONG TargetId);
PVOID YdSrbGetScsiExData(_In_ PSTORAGE_REQUEST_BLOCK Srb, _In_ SRBEXDATATYPE Type);
BOOLEAN YdSrbGetPnpAction(_In_ PSTORAGE_REQUEST_BLOCK Srb, _Out_ STOR_PNP_ACTION *Action,
                          _Out_ PULONG Flags);

/* 小工具 */
static __inline ULONG YdRoundDownSector(ULONG Value, ULONG SectorSize)
{
    return (SectorSize == 0) ? 0 : (Value - (Value % SectorSize));
}
