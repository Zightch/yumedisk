/*++
    YumeDiskSCSI - 单单元 StorPort miniport 的内部类型与接口。

    模型（docs/projects/driver/model.md 的“SCSI 子适配器与单元”）：
      每个 adapter 实例就是一块盘，只有 bus0/target0/lun0。没有多 target 表、
      没有目标解析、没有控制器作业队列、没有媒体 worker。

    路径模式在建盘时固定：
      Page  section 视图 + 每单元 PASSIVE page worker，每请求 MDL/锁页；
      Slot  批队列，数据面字段与旧实现一致。

    自旋锁互不嵌套。PASSIVE 路径可在持有 LifecycleMutex 时短暂获取单元锁。
      Unit->Lock       单元状态、媒体视图、页请求队列、数据面队列与计数、flush 队列；
      Adapter->EventLock    会话级事件通道；
      Adapter->SessionLock  端点与会话闸门；
      Adapter->LifecycleMutex  Configure / Remove / PnP 拆除（PASSIVE）。
--*/

#pragma once

#include <ntddk.h>
#include <storport.h>
#include <srbhelper.h>
#include <ntddscsi.h>
#include <ntddstor.h>

#include "completion.h"

#define YD_MESSAGE_BASE         ((ULONG)YUMEDISK_MESSAGE_BASE_SIZE)
#define YD_MAX_TRANSFER         (1024UL * 1024UL)
#define YD_ROOT_PATH_ID         0UL
#define YD_TARGET_ID            0UL
#define YD_ROOT_LUN             0UL

/* 同一时刻只有一个单元、一次安全弹出，记录队列按 8 条构造足够。
   DeviceRemoved 由 KMDF 生成，miniport 只产生 StopRequest。 */
#define YD_EVENT_RECORD_MAX     8UL

#define YD_TAG_JOB              'JdsY'

typedef struct _YD_ADAPTER YD_ADAPTER;
typedef struct _YD_UNIT YD_UNIT;

typedef enum _YD_UNIT_STATE {
    YdUnitCreating = 0,     /* HwInitialize 完成，未 ConfigureUnit */
    YdUnitPreparing,        /* ConfigureUnit 完成，等 PrepareReady 结果 */
    YdUnitReady,            /* PrepareReady 成功；媒体就绪 */
    YdUnitRemoving,         /* 冷拔/弹出收尾，已关门，等待停止完成 */
    YdUnitTerminated        /* 终态：不再暴露，不再接受配置 */
} YD_UNIT_STATE;

typedef enum _YD_PATH_MODE {
    YdPathSlot = 0,
    YdPathPage = 1
} YD_PATH_MODE;

typedef struct _YD_GEOMETRY {
    ULONG SectorSize;
    ULONG64 SectorCount;
    BOOLEAN ReadOnly;
    BOOLEAN Present;
} YD_GEOMETRY;

typedef struct _YD_VIEW {
    ULONG64 Base;           /* MmMapViewInSystemSpace 返回的基址 */
    ULONG64 Size;           /* 视图大小（可能大于磁盘大小） */
} YD_VIEW;

/* ------------------------------------------------------------------ */
/* 一个 READ SRB 一个事件。ACK 或拆除从 PendingReadList 摘下后独占该作业。 */
/* ------------------------------------------------------------------ */

typedef struct _YD_READ_JOB {
    LIST_ENTRY Link;            /* PendingReadList -> 锁外处理 -> DoneJobs */
    YD_UNIT *Unit;
    PSTORAGE_REQUEST_BLOCK Srb;
    ULONG64 EventId;
    ULONG64 Lba;
    ULONG BlockCount;
    ULONG DataLength;
    BOOLEAN Issued;
    NTSTATUS Status;
} YD_READ_JOB;

typedef struct _YD_READ_BATCH {
    LIST_ENTRY Link;            /* Unit->PostedReadBatches */
    YD_UNIT *Unit;
    ULONG64 BatchId;            /* Header.TxId */
    ULONG64 ResultVa;
    ULONG SlotCount;
    ULONG NextSlot;
    ULONG GroupId;
    YD_COMPLETION Completion;

    NTSTATUS ResultStatus;
    YUMEDISK_READ_BATCH_RESULT Result;
} YD_READ_BATCH;

/* ------------------------------------------------------------------ */
/* 写：一个 WRITE SRB 一个 EventId，按槽容量切成 seq fragment            */
/* ------------------------------------------------------------------ */

typedef struct _YD_WRITE_JOB {
    LIST_ENTRY Link;            /* Unit->PendingWriteList */
    YD_UNIT *Unit;
    PSTORAGE_REQUEST_BLOCK Srb;
    ULONG64 EventId;
    ULONG64 Lba;
    ULONG TotalBytes;
    ULONG PayloadBytes;
    ULONG TotalSeq;
    ULONG NextIssueSeq;
    ULONG AckedCount;           /* 成功 ack 的 seq 数（决定成功完成） */
    ULONG DrainFragments;
    ULONG DirectCopiesPending;
    ULONG64 FillBatchId;
    NTSTATUS FinalStatus;
    BOOLEAN Queued;
    struct _YD_WRITE_CLOSE *Close; /* 提交时预分配；完成时填入并挂到 WriteCloseList */
    UCHAR AckBitmap[1];          /* 随作业分配，每个可能的 seq 一位 */
} YD_WRITE_JOB;

/* 已完成原始 SRB 的写事件终态。事件完成时驱动填入 Status 并挂到
   Unit->WriteCloseList，随下一次结果送给宿主；交付即摘链。
   Status：0 表示所有已发分片都成功、系统写请求成功；负值表示首个真实失败
   （分片失败、SRB 失败、或未发完即被取消）。失败终态立即交付，不等宿主补
   未回分片的 ack：这些分片的数据无论如何要回滚。只对至少发过一个分片的事件
   建 close，宿主没见过的事件不产生 close。 */
typedef struct _YD_WRITE_CLOSE {
    LIST_ENTRY Link;            /* Unit->WriteCloseList */
    ULONG64 EventId;
    NTSTATUS Status;
} YD_WRITE_CLOSE;

typedef struct _YD_WRITE_BATCH {
    LIST_ENTRY Link;            /* Unit->PostedWriteBatches */
    YD_UNIT *Unit;
    ULONG64 BatchId;
    ULONG64 ResultVa;
    ULONG SlotCount;
    ULONG SlotCapacity;
    ULONG PayloadCapacity;
    ULONG NextSlot;
    ULONG PendingAtFull;
    ULONG InFlight;
    YD_COMPLETION Completion;
    BOOLEAN FlushRequested;
    BOOLEAN CancelRequested;

    ULONG ResultPending;
    /* 逐项 ack 完成码，与请求里 ack 数组同序，每项 2 bit。分配时清零，
       YdWriteSettleAckList 按项填码，随结果写给宿主。 */
    UINT64 AckStatus[2];
} YD_WRITE_BATCH;

/* ------------------------------------------------------------------ */
/* 每 adapter 事件通道：一个挂起提交 + 定长记录队列                     */
/* ------------------------------------------------------------------ */

typedef struct _YD_EVENT_CHANNEL {
    YD_COMPLETION Completion;
    PYUMEDISK_DISK_EVENT Output;
    ULONG Attempts[YD_EVENT_RECORD_MAX];
    ULONG Head;
    ULONG Count;
    BOOLEAN Faulted;
    BOOLEAN Closed;
} YD_EVENT_CHANNEL;

/* ------------------------------------------------------------------ */
/* flush worker 作业                                                    */
/* ------------------------------------------------------------------ */

typedef enum _YD_FLUSH_KIND {
    YdFlushKindFlush = 0,       /* SYNCHRONIZE CACHE / SRB_FUNCTION_FLUSH */
    YdFlushKindEject            /* START STOP UNIT(LoEj=1) */
} YD_FLUSH_KIND;

typedef struct _YD_FLUSH_JOB {
    LIST_ENTRY Link;            /* Unit->FlushList */
    YD_FLUSH_KIND Kind;
    PSTORAGE_REQUEST_BLOCK Srb;
    ULONG64 Watermark;
    ULONG Attempt;              /* 弹出：单元内的尝试号 */
} YD_FLUSH_JOB;

/* ------------------------------------------------------------------ */
/* 单元                                                                 */
/* ------------------------------------------------------------------ */

struct _YD_UNIT {
    YD_ADAPTER *Adapter;
    KSPIN_LOCK Lock;

    /* 状态与几何：进入 Ready 后模式只读。 */
    YD_UNIT_STATE State;
    YD_PATH_MODE Mode;
    BOOLEAN MediaPresent;
    BOOLEAN ReadOnly;
    BOOLEAN UaPending;
    ULONG SectorSize;
    ULONG DiskHandle;           /* 槽事件/槽头里交给应用的盘句柄 */
    ULONG64 SectorCount;
    ULONG64 DiskSizeBytes;

    /* 安全弹出。EjectPending 在受理时置位，弹出成功或失败时都清除：失败后
       单元保持 Ready 并重新接受新写，下一次弹出可以重走。 */
    BOOLEAN EjectPending;
    BOOLEAN EjectActive;
    BOOLEAN StopAckWaiting;
    ULONG StopAttempt;
    NTSTATUS StopAckStatus;
    KEVENT StopAckEvent;

    /* 两段握手：ConfigureUnit 把单元推进到 Preparing；常驻 worker 发
       PrepareReady，结果落地并（成功时）发完总线变化后 signal
       PrepareDoneEvent。失败可能早于 Watch 安装，保留首次失败原因。 */
    KEVENT PrepareDoneEvent;
    NTSTATUS PrepareFailure;

    /* 页路径视图、请求队列与 rundown。PageWrites 统计“已入队未完成 + 正在
       拷贝”的页写，页读不进入 flush 谓词。PageStop 只由拆除路径置位；
       page worker 只在页路径 ConfigureUnit 时创建（槽路径单元没有该线程）。 */
    YD_VIEW View;
    EX_RUNDOWN_REF Rundown;
    ULONG PageWrites;
    LIST_ENTRY PageList;
    KEVENT PageWake;            /* SynchronizationEvent */
    KEVENT PageExited;          /* NotificationEvent，worker 退出前置位 */
    BOOLEAN PageStop; /* Unit->Lock protects both admission and worker exit. */
    volatile LONG PageStarted;

    /* 事件编号水位。 */
    ULONG64 ReadEventHighWater;
    ULONG64 WriteEventHighWater;

    /* 数据面私有状态（Unit->Lock 保护）。Reads / Writes 统计原始 READ/WRITE
       SRB：受理时加一，job 进入 DoneJobs、确定不会再碰数据面时减一。SRB 的
       实际完成发生在之后，不参与数据面空闲判定。UnissuedReads 仍是尚未填槽的
       读作业数。 */
    ULONG Reads;
    ULONG UnissuedReads;
    ULONG Writes;
    ULONG ReadGroupCursor;
    LIST_ENTRY PostedReadBatches;
    LIST_ENTRY PendingReadList;
    LIST_ENTRY PostedWriteBatches;
    LIST_ENTRY PendingWriteList;
    /* 已完成、终态等待随结果交付给宿主的写事件（Unit->Lock 保护）。 */
    LIST_ENTRY WriteCloseList;
    ULONG WriteCloseDeliveries; /* 已从队列取走终态、尚未完成回调的异步批数，受 Unit->Lock 保护。 */

    /* flush 队列与 abort 位（Unit->Lock 保护）。FlushJobs 是本单元尚未
       执行完的 flush/eject 作业数；RemoveUnit 等它归零。 */
    LIST_ENTRY FlushList;
    ULONG FlushJobs;
    BOOLEAN AbortRequested;

    YD_COMPLETION Watch;
};

/* ------------------------------------------------------------------ */
/* adapter                                                              */
/* ------------------------------------------------------------------ */

struct _YD_ADAPTER {
    BOOLEAN Initialized;
    PVOID StorPortHandle;

    KSPIN_LOCK SessionLock;
    BOOLEAN EndpointAttached;
    BOOLEAN EndpointClosing;

    KSPIN_LOCK EventLock;
    YD_EVENT_CHANNEL EventChannel;

    volatile LONG64 NextEventId;

    KMUTEX LifecycleMutex;

    /* flush worker 与等待事件。 */
    KEVENT FlushWake;           /* SynchronizationEvent */
    KEVENT FlushExit;           /* NotificationEvent */
    KEVENT FlushProgress;       /* NotificationEvent */
    KEVENT AbortEvent;          /* NotificationEvent */
    KEVENT WorkerIdle;          /* NotificationEvent，FlushJobs 为零，包括退出时取消的作业 */
    KEVENT WorkerExited;        /* NotificationEvent，worker 即将终止 */
    PETHREAD FlushThread;
    volatile LONG FlushStop;

    /* PrepareReady 常驻 worker 与停止信号。worker 在 HwInitialize 创建；
       ConfigureUnit 只置 PrepareRequested 并 signal PrepareRequestEvent，
       不在控制命令栈里建线程。PrepareStop 置位后 worker 不再访问单元；
       PrepareStopEvent 唤醒等待 PrepareReady 结果的 PnP 路径；PrepareExited
       在 worker 退出前置位，适配器停止时等它。 */
    KEVENT PrepareRequestEvent; /* SynchronizationEvent */
    KEVENT PrepareStopEvent;    /* NotificationEvent */
    KEVENT PrepareExited;       /* NotificationEvent */
    volatile LONG PrepareRequested;
    volatile LONG PrepareStop;
    volatile LONG PrepareStarted;

    YD_UNIT Unit;
};
