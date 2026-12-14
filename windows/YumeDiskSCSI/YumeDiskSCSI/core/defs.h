/*++
    YumeDiskSCSI - 单单元 StorPort miniport 的内部类型与接口。

    模型（docs/projects/driver/model.md 的“SCSI 子适配器与单元”）：
      每个 adapter 实例就是一块盘，只有 bus0/target0/lun0。没有多 target 表、
      没有目标解析、没有控制器作业队列、没有媒体 worker。

    路径模式在建盘时固定：
      Page  section 视图 + 每单元 PASSIVE page worker，每请求 MDL/锁页；
      Slot  批队列，数据面字段与旧实现一致。

    锁（互不嵌套）：
      Unit->Lock       单元状态、媒体视图、页请求队列、数据面队列与计数、flush 队列；
      Adapter->EventLock    会话级事件通道；
      Adapter->SessionLock  端点与会话闸门；
      Adapter->LifecycleMutex  Configure / Remove / Detach / StopResponse / PnP 拆除（PASSIVE）。
--*/

#pragma once

#include <ntddk.h>
#include <storport.h>
#include <srbhelper.h>
#include <ntddscsi.h>
#include <ntddstor.h>

#include "../../../shared/yumedisk_proto.h"

#define YD_MESSAGE_BASE         ((ULONG)YUMEDISK_MESSAGE_BASE_SIZE)
#define YD_MAX_TRANSFER         (1024UL * 1024UL)
#define YD_PHYSICAL_BREAKS      0x200UL
#define YD_DIRECT_COPY_MAX      (1024UL * 1024UL)
#define YD_ROOT_PATH_ID         0UL
#define YD_TARGET_ID            0UL
#define YD_ROOT_LUN             0UL

#define YD_FLUSH_BUDGET_MS          30000UL
#define YD_EJECT_DRAIN_MS           5000UL
#define YD_STOP_RESPONSE_TIMEOUT_MS 3000UL

/* 同一时刻只有一个单元、一次安全弹出，记录队列按 8 条构造足够。
   DeviceRemoved 由 KMDF 生成，miniport 只产生 StopRequest。 */
#define YD_EVENT_RECORD_MAX     8UL

#define YD_READ_IDLE_FLAG       YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE

#define YD_TAG_READ             'RdsY'
#define YD_TAG_FRAG             'FdsY'
#define YD_TAG_WRITE            'WdsY'
#define YD_TAG_RBATCH           'CdsY'
#define YD_TAG_WBATCH           'BdsY'
#define YD_TAG_BITMAP           'PdsY'
#define YD_TAG_JOB              'JdsY'
#define YD_TAG_CLOSE            'KdsY'
#define YD_TAG_PREPARE          'QdsY'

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

/* 页路径请求：StartIo 只入队，单元 PASSIVE worker 每笔重新建 MDL/锁页。 */
typedef struct _YD_PAGE_JOB {
    LIST_ENTRY Link;        /* Unit->PageList */
    PSTORAGE_REQUEST_BLOCK Srb;
    ULONG64 Offset;
    ULONG Length;
    BOOLEAN IsWrite;
} YD_PAGE_JOB;

/* ------------------------------------------------------------------ */
/* 读：一个 READ SRB = 一个读事件 = 一个 fragment；READ_BATCH 的一个批里可以
   混有多个 SRB 的事件。 */
/* ------------------------------------------------------------------ */

typedef struct _YD_READ_JOB YD_READ_JOB;

typedef struct _YD_READ_FRAGMENT {
    LIST_ENTRY Link;            /* Unit->PendingReadList */
    YD_READ_JOB *Owner;
    ULONG64 EventId;
    ULONG64 Lba;
    ULONG BlockCount;
    ULONG DataLength;
    ULONG ByteOffset;           /* 相对原始 SRB DataBuffer */
    BOOLEAN Issued;
    BOOLEAN Settled;
} YD_READ_FRAGMENT;

struct _YD_READ_JOB {
    YD_UNIT *Unit;
    PSTORAGE_REQUEST_BLOCK Srb;
    ULONG FragmentCount;
    ULONG64 Outstanding;
    ULONG Copies;               /* 锁外正在写进 SRB 缓冲的 ack 数 */
    NTSTATUS FirstStatus;
    BOOLEAN Done;
    LIST_ENTRY DoneLink;
    YD_READ_FRAGMENT Fragments[1];
};

typedef struct _YD_READ_BATCH {
    LIST_ENTRY Link;            /* Unit->PostedReadBatches */
    YD_UNIT *Unit;
    ULONG64 BatchId;            /* Header.TxId */
    ULONG64 ResultVa;
    ULONG Capacity;
    ULONG SlotCount;
    ULONG NextSlot;
    ULONG GroupId;
    UINT64 CompletionContext;
    UINT64 Token;
    UINT64 CompletionRoutine;

    BOOLEAN Retired;
    BOOLEAN ResultIdle;
    ULONG ResultEventCount;
    ULONG ResultPending;
    NTSTATUS ResultStatus;
    ULONG AckFailureCount;
    NTSTATUS AckFailureStatus;
    UINT64 AckGoneBitmap;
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
    ULONG AckedSeqCount;        /* 已消费 ack 的 seq 数（成功或失败都算） */
    ULONG DrainFragments;
    ULONG DirectCopiesPending;
    ULONG64 FillBatchId;
    PUCHAR AckBitmap;
    ULONG AckBits;
    NTSTATUS FinalStatus;
    BOOLEAN Queued;
    BOOLEAN Completed;
    LIST_ENTRY DoneLink;
    struct _YD_WRITE_CLOSE *Close; /* 提交时预分配；完成时填入并挂到 WriteCloseList */
} YD_WRITE_JOB;

/* 已完成原始 SRB、等宿主消费完已发分片的写事件。事件完成时填入 Status 并
   挂到 Unit->WriteCloseList，随下一次结果送给宿主。
   Status：0 表示所有已发分片都成功、系统写请求成功；负值表示首个真实失败
   （分片失败、SRB 失败、或未发完即被取消）。
   Remaining 只统计已发出的 seq；AckBits 是事件完成时的已发 seq 数，更后面的
   seq 从未发出，迟到的 ack 不得扣减 Remaining。 */
typedef struct _YD_WRITE_CLOSE {
    LIST_ENTRY Link;            /* Unit->WriteCloseList */
    ULONG64 EventId;
    NTSTATUS Status;
    ULONG Remaining;            /* 已发但还没被消费的片段数 */
    PUCHAR AckBitmap;
    ULONG AckBits;
} YD_WRITE_CLOSE;

typedef struct _YD_WRITE_BATCH {
    LIST_ENTRY Link;            /* Unit->PostedWriteBatches */
    YD_UNIT *Unit;
    ULONG64 BatchId;
    ULONG64 ResultVa;
    ULONG Capacity;
    ULONG SlotCount;
    ULONG SlotCapacity;
    ULONG PayloadCapacity;
    ULONG NextSlot;
    ULONG PendingAtFull;
    ULONG InFlight;
    ULONG GroupId;
    UINT64 CompletionContext;
    UINT64 Token;
    UINT64 CompletionRoutine;
    BOOLEAN FlushRequested;
    BOOLEAN CancelRequested;

    BOOLEAN Retired;
    ULONG ResultFilled;
    ULONG ResultPending;
    NTSTATUS ResultStatus;
    ULONG AckFailureCount;
    NTSTATUS AckFailureStatus;
    UINT64 AckGoneBitmap;
} YD_WRITE_BATCH;

/* ------------------------------------------------------------------ */
/* 每 adapter 事件通道：一个挂起提交 + 定长记录队列                     */
/* ------------------------------------------------------------------ */

typedef struct _YD_EVENT_RECORD {
    ULONG Kind;
    ULONG Flags;                /* StopRequest: attempt */
    NTSTATUS Status;
    ULONG DiskHandle;           /* miniport 一律写 0，KMDF 交付前改写为盘句柄 */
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
    YD_EVENT_RECORD Records[YD_EVENT_RECORD_MAX];
    ULONG Head;
    ULONG Count;
    BOOLEAN Faulted;
    BOOLEAN Closed;
} YD_EVENT_CHANNEL;

/* ------------------------------------------------------------------ */
/* flush worker 作业                                                    */
/* ------------------------------------------------------------------ */

typedef enum _YD_CDB_INTENT {
    YdCdbIntentNoOp = 0,
    YdCdbIntentEject,
    YdCdbIntentFlush,
    YdCdbIntentStart
} YD_CDB_INTENT;

typedef struct _YD_CDB_REQUEST {
    YD_CDB_INTENT Intent;
    BOOLEAN NoFlush;
} YD_CDB_REQUEST;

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

/* UnitWatch：KMDF 挂起、miniport 在单元停止时完成一次。 */
typedef struct _YD_WATCH {
    BOOLEAN Pending;
    UINT64 CompletionContext;
    UINT64 Token;
    UINT64 CompletionRoutine;
} YD_WATCH;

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
       PrepareDoneEvent。单元状态与这个事件是结果的全部来源。 */
    KEVENT PrepareDoneEvent;

    /* 页路径视图、请求队列与 rundown。PageWrites 统计“已入队未完成 + 正在
       拷贝”的页写，页读不进入 flush 谓词。PageStop/PageAborted 只由拆除路径置位；
       page worker 只在页路径 ConfigureUnit 时创建（槽路径单元没有该线程）。 */
    YD_VIEW View;
    EX_RUNDOWN_REF Rundown;
    ULONG PageWrites;
    LIST_ENTRY PageList;
    KEVENT PageWake;            /* SynchronizationEvent */
    KEVENT PageExited;          /* NotificationEvent，worker 退出前置位 */
    volatile LONG PageStop;
    volatile LONG PageAborted;
    volatile LONG PageStarted;

    /* 事件编号水位。 */
    ULONG64 ReadEventHighWater;
    ULONG64 WriteEventHighWater;

    /* 数据面私有状态（Unit->Lock 保护）。Reads / Writes 统计原始 READ/WRITE
       SRB：受理时加一，job 进入 DoneJobs、确定不会再碰数据面时减一。SRB 的
       实际完成发生在之后，不参与数据面空闲判定。UnissuedReads 仍是尚未填槽的
       读 fragment 数。 */
    ULONG Reads;
    ULONG UnissuedReads;
    ULONG Writes;
    ULONG ReadGroupCursor;
    LIST_ENTRY PostedReadBatches;
    LIST_ENTRY PendingReadList;
    LIST_ENTRY PostedWriteBatches;
    LIST_ENTRY PendingWriteList;
    /* 已完成、等宿主 ack 收口后随结果确认的写事件（Unit->Lock 保护）。 */
    LIST_ENTRY WriteCloseList;

    /* flush 队列与 abort 位（Unit->Lock 保护）。FlushJobs 是本单元尚未
       执行完的 flush/eject 作业数；RemoveUnit 等它归零。 */
    LIST_ENTRY FlushList;
    ULONG FlushJobs;
    BOOLEAN AbortRequested;

    YD_WATCH Watch;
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
    KEVENT WorkerIdle;          /* NotificationEvent，队列空且 worker 不在执行 */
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

/* ------------------------------------------------------------------ */
/* core/memory.c                                                       */
/* ------------------------------------------------------------------ */

PVOID YdAlloc(SIZE_T Bytes, ULONG Tag);
VOID YdFree(PVOID Ptr);

/* ------------------------------------------------------------------ */
/* core/protocol.c                                                     */
/* ------------------------------------------------------------------ */

NTSTATUS YdValidateHeader(
    _In_reads_bytes_(Length) PYUMEDISK_MESSAGE Message,
    _In_ ULONG Length,
    _Out_ PULONG PayloadLength);

NTSTATUS YdEndpointReady(_Inout_ YD_ADAPTER *Adapter);
/* 只检查适配器是否正在停止：Detach 在端点已摘时仍然幂等成功。 */
NTSTATUS YdEndpointClosing(_Inout_ YD_ADAPTER *Adapter);

BOOLEAN YdSrbGetAddress(_In_ PSTORAGE_REQUEST_BLOCK Srb);
PVOID YdSrbGetScsiExData(_In_ PSTORAGE_REQUEST_BLOCK Srb, _In_ SRBEXDATATYPE Type);
BOOLEAN YdSrbGetPnpAction(
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _Out_ STOR_PNP_ACTION *Action,
    _Out_ PULONG Flags);

/* ------------------------------------------------------------------ */
/* scsi/sense.c                                                        */
/* ------------------------------------------------------------------ */

VOID YdSrbSetStatus(_Inout_ PSTORAGE_REQUEST_BLOCK Srb, _In_ NTSTATUS Status);
VOID YdSrbFailSense(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UCHAR SrbStatus,
    _In_ UCHAR SenseKey,
    _In_ UCHAR Asc,
    _In_ UCHAR Ascq);
VOID YdSrbNotifyComplete(_Inout_ YD_ADAPTER *Adapter, _Inout_ PSTORAGE_REQUEST_BLOCK Srb);
VOID YdSrbComplete(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ NTSTATUS Status);

/* ------------------------------------------------------------------ */
/* unit/unit.c                                                         */
/* ------------------------------------------------------------------ */

VOID YdUnitInit(_Inout_ YD_UNIT *Unit, _Inout_ YD_ADAPTER *Adapter);
VOID YdUnitGetGeometry(_In_ YD_UNIT *Unit, _Out_ YD_GEOMETRY *Geometry);
BOOLEAN YdUnitConsumeUa(_Inout_ YD_UNIT *Unit);
BOOLEAN YdUnitIsPresent(_In_ YD_UNIT *Unit);
BOOLEAN YdUnitEjectPending(_In_ YD_UNIT *Unit);
BOOLEAN YdUnitAbortRequested(_In_ YD_UNIT *Unit);
VOID YdUnitSignalProgress(_In_ YD_UNIT *Unit);

NTSTATUS YdUnitConfigure(_Inout_ YD_ADAPTER *Adapter,
                         _In_ const YUMEDISK_CONFIGURE_UNIT *Configure);
/* HwInitialize（PASSIVE）创建常驻 PrepareReady worker；失败让适配器启动失败。 */
NTSTATUS YdPrepareStart(_Inout_ YD_ADAPTER *Adapter);
/* ConfigureUnit 返回后请求 PrepareReady；只置位唤醒 worker，不阻塞。 */
NTSTATUS YdUnitRequestPrepare(_Inout_ YD_ADAPTER *Adapter);
/* 适配器停止：置停止标志、唤醒 worker 并等它退出。PASSIVE。 */
VOID YdPrepareStop(_Inout_ YD_ADAPTER *Adapter);
/* Preparing 期间收到系统移除：TRUE 表示调用方要先等 PrepareReady 结果
   （PrepareDoneEvent），再拆除。 */
BOOLEAN YdUnitBeginRemoval(_Inout_ YD_UNIT *Unit);
/* 等 PrepareReady 结果或适配器停止；PASSIVE。 */
VOID YdUnitWaitPrepare(_Inout_ YD_UNIT *Unit);
/* 自己取 LifecycleMutex 后拆除；PnP 与适配器停止用这个入口。 */
VOID YdUnitTearDown(_Inout_ YD_UNIT *Unit, _In_ BOOLEAN NotifyBusChange);
/* 调用方已持有 Adapter->LifecycleMutex；直连的 RemoveUnit / Detach 入口用。 */
VOID YdUnitTearDownLocked(_Inout_ YD_UNIT *Unit, _In_ BOOLEAN NotifyBusChange);
VOID YdUnitEjectFinish(
    _Inout_ YD_UNIT *Unit,
    _Inout_opt_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ BOOLEAN Success,
    _In_ NTSTATUS FailStatus);

BOOLEAN YdUnitBeginEject(_Inout_ YD_UNIT *Unit, _Inout_ PSTORAGE_REQUEST_BLOCK Srb);
NTSTATUS YdUnitWatchSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ UINT64 CompletionRoutine);

/* ------------------------------------------------------------------ */
/* media/media.c                                                       */
/* ------------------------------------------------------------------ */

NTSTATUS YdMediaMapView(
    _Inout_ YD_UNIT *Unit,
    _In_ PVOID Section,
    _In_ ULONG64 Size,
    _Out_ YD_VIEW *View);
VOID YdMediaUnmapView(_Inout_ YD_VIEW *View);
NTSTATUS YdPageStart(_Inout_ YD_UNIT *Unit);
VOID YdPageStop(_Inout_ YD_UNIT *Unit);
/* 准入并入队时返回 STATUS_PENDING，SRB 由 page worker 异步完成；
   其余返回值表示未入队，调用方立即按该状态完成。 */
NTSTATUS YdPageSubmit(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG64 Offset,
    _In_ ULONG Length,
    _In_ BOOLEAN IsWrite);

/* ------------------------------------------------------------------ */
/* queue/batch/shared.c                                                */
/* ------------------------------------------------------------------ */

PUCHAR YdReadSlotAddress(_In_ const YD_READ_BATCH *Batch, _In_ ULONG Slot);
PUCHAR YdWriteSlotAddress(_In_ const YD_WRITE_BATCH *Batch, _In_ ULONG Slot);
ULONG YdWritePayloadCapacity(_In_ ULONG SlotCapacity, _In_ ULONG SectorSize);

/* ------------------------------------------------------------------ */
/* queue/read                                                          */
/* ------------------------------------------------------------------ */

BOOLEAN YdReadQueue(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG64 Lba);
NTSTATUS YdReadBatchSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ UINT64 CompletionRoutine);

BOOLEAN YdReadCancelBatch(_Inout_ YD_UNIT *Unit, _In_ ULONG64 BatchId, _In_ NTSTATUS Status);
BOOLEAN YdReadFillLocked(_Inout_ YD_UNIT *Unit, _Inout_ PLIST_ENTRY Completed);
/* 锁内：job 进入 DoneJobs 时递减 Reads；之后不会再有数据面工作碰这个 job。 */
VOID YdReadJobDoneLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_READ_JOB *Job,
    _Inout_ PLIST_ENTRY DoneJobs);
VOID YdReadSweepLocked(
    _Inout_ YD_UNIT *Unit,
    _In_ NTSTATUS Status,
    _Inout_ PLIST_ENTRY DoneBatches,
    _Inout_ PLIST_ENTRY DoneJobs);
VOID YdReadCompleteRetired(_Inout_ PLIST_ENTRY Completed);
VOID YdReadCompleteJobs(_Inout_ PLIST_ENTRY Completed);

/* ------------------------------------------------------------------ */
/* queue/write                                                         */
/* ------------------------------------------------------------------ */

BOOLEAN YdWriteQueue(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG64 Lba);
VOID YdWriteDrain(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PLIST_ENTRY DoneBatches,
    _Inout_ PLIST_ENTRY DoneJobs);
VOID YdWriteSweepLocked(
    _Inout_ YD_UNIT *Unit,
    _In_ NTSTATUS Status,
    _Inout_ PLIST_ENTRY DoneBatches,
    _Inout_ PLIST_ENTRY DoneJobs);
BOOLEAN YdWriteMaybeCompleteLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_WRITE_JOB *Job,
    _Inout_ PLIST_ENTRY DoneJobs);
VOID YdWriteCompleteJob(_Inout_ YD_WRITE_JOB *Job);
VOID YdWriteCompleteJobs(_Inout_ PLIST_ENTRY Done);

/* 写事件终态：把已完成且所有已发分片都被消费的确认项填进结果并同时摘链。
   驱动是写事件终态的唯一权威，Status 由驱动按分片 ack 与 SRB 结果给出。
   调用方持有 Unit->Lock。Fill 每次都会写 ClosedCount（没有就写 0）。 */
VOID YdWriteCloseFillLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PYUMEDISK_WRITE_BATCH_RESULT Result);
/* 拆除：释放所有待确认项，宿主靠移除/关闭收尾。调用方持有 Unit->Lock。 */
VOID YdWriteCloseSweepLocked(_Inout_ YD_UNIT *Unit);

NTSTATUS YdWriteBatchSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ UINT64 CompletionRoutine);

NTSTATUS YdWriteSettleAck(
    _Inout_ YD_UNIT *Unit,
    _In_ const YUMEDISK_WRITE_ACK_RANGE *Ack,
    _Inout_ PLIST_ENTRY DoneJobs);

BOOLEAN YdWriteBatchCancelLocked(
    _Inout_ YD_UNIT *Unit,
    _In_ ULONG64 BatchId,
    _In_ NTSTATUS Status,
    _Inout_ PLIST_ENTRY DoneBatches);
BOOLEAN YdWriteCancelBatch(_Inout_ YD_UNIT *Unit, _In_ ULONG64 BatchId, _In_ NTSTATUS Status);
VOID YdWriteRetireBatchLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_WRITE_BATCH *Batch,
    _In_ NTSTATUS Status,
    _Inout_ PLIST_ENTRY DoneBatches);
VOID YdWriteCheckRetireBatchLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_WRITE_BATCH *Batch,
    _Inout_ PLIST_ENTRY DoneBatches);
VOID YdWriteCompleteBatches(_Inout_ PLIST_ENTRY Done);

/* ------------------------------------------------------------------ */
/* queue/event/event.c                                                 */
/* ------------------------------------------------------------------ */

NTSTATUS YdEventSubmitSlot(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ UINT64 CompletionRoutine);
VOID YdEventInitChannel(_Inout_ YD_ADAPTER *Adapter);
VOID YdEventCloseChannel(_Inout_ YD_ADAPTER *Adapter, _In_ NTSTATUS Status);
VOID YdEventPostStopRequest(_Inout_ YD_ADAPTER *Adapter, _In_ ULONG Attempt);
VOID YdEventWithdrawStopRequest(_Inout_ YD_ADAPTER *Adapter, _In_ ULONG Attempt);

/* ------------------------------------------------------------------ */
/* queue/lifecycle/flush.c                                             */
/* ------------------------------------------------------------------ */

NTSTATUS YdFlushStart(_Inout_ YD_ADAPTER *Adapter);
VOID YdFlushStop(_Inout_ YD_ADAPTER *Adapter);
NTSTATUS YdFlushSubmit(_Inout_ YD_UNIT *Unit, _Inout_ PSTORAGE_REQUEST_BLOCK Srb);
VOID YdFlushEnqueueLocked(_Inout_ YD_UNIT *Unit, _Inout_ YD_FLUSH_JOB *Job);
BOOLEAN YdDataFlushDrained(_In_ YD_UNIT *Unit, _In_ ULONG64 Watermark, _In_ BOOLEAN WaitCloses);
BOOLEAN YdDataFlushDrainedLocked(_In_ YD_UNIT *Unit, _In_ ULONG64 Watermark, _In_ BOOLEAN WaitCloses);
VOID YdFlushWaitIdle(_Inout_ YD_UNIT *Unit);

/* ------------------------------------------------------------------ */
/* scsi/commands.c                                                     */
/* ------------------------------------------------------------------ */

BOOLEAN YdScsiStartIo(_Inout_ YD_ADAPTER *Adapter, _Inout_ PSTORAGE_REQUEST_BLOCK Srb);
BOOLEAN YdHandleCdb(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ const UCHAR *Cdb,
    _In_ ULONG CdbLength);

/* ------------------------------------------------------------------ */
/* control/control.c + control/endpoint.c                              */
/* ------------------------------------------------------------------ */

/* 直连控制命令处理器：自己校验头与载荷，调用方已通过端点/会话闸门。 */
NTSTATUS YdConfigureUnit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize);
/* 冷拔单元：直连 RemoveUnit 入口，先取 LifecycleMutex。 */
NTSTATUS YdUnitRemove(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize);
/* 撤端点并关闭事件通道；不拆单元（单元由 RemoveUnit/PnP/适配器停止收尾）。 */
NTSTATUS YdDetachControl(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize);
NTSTATUS YdStopResponse(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize);
NTSTATUS YdNotifyDataChanged(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize);
LONG YdControlSubmit(
    _In_ UINT64 MiniportContext,
    _In_ UINT64 CompletionContext,
    _In_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 Token,
    _In_ UINT64 CompletionRoutine);
NTSTATUS YdCancelSlotSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ UINT64 CompletionRoutine);

/* ------------------------------------------------------------------ */
/* adapter/adapter.c                                                   */
/* ------------------------------------------------------------------ */

NTSTATUS YdAdapterStart(_Inout_ YD_ADAPTER *Adapter, _In_ PVOID StorPortHandle);
VOID YdAdapterStop(_Inout_ YD_ADAPTER *Adapter);
VOID YdAdapterBusChange(_Inout_ YD_ADAPTER *Adapter);
/* 启动结果反向上报给总线：HwInitialize 末尾调用一次（成功或失败）。 */
VOID YdReportAdapterState(_Inout_ YD_ADAPTER *Adapter, _In_ NTSTATUS Status);
BOOLEAN YdAdapterPnp(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb);
SCSI_UNIT_CONTROL_STATUS YdAdapterUnitControl(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ SCSI_UNIT_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters);
SCSI_ADAPTER_CONTROL_STATUS YdAdapterAdapterControl(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ SCSI_ADAPTER_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters);

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */

static __inline ULONG
YdRoundDownSector(_In_ ULONG Value, _In_ ULONG SectorSize)
{
    return (SectorSize == 0) ? 0 : (Value - (Value % SectorSize));
}
