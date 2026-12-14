#pragma once

#include <ntddk.h>
#include <wdf.h>

/* 不在驱动的默认头文件集里导出声明，自己声明一次，miniport.c/bus.c 共用。 */
NTSYSAPI
PDEVICE_OBJECT
NTAPI
IoGetDeviceAttachmentBaseRef(
    _In_ PDEVICE_OBJECT DeviceObject);

#include "../../../shared/yumedisk_proto.h"

/* ------------------------------------------------------------------ */
/* Pool tags                                                           */
/* ------------------------------------------------------------------ */

#define CONTROL_TAG_MESSAGE 'MMYD'
#define CONTROL_TAG_SLOT    'SMYD'
#define CONTROL_TAG_POOL    'PMYD'
#define CONTROL_TAG_SECTION 'CMYD'

/* ------------------------------------------------------------------ */
/* Fixed sizes, ids and periods                                        */
/* ------------------------------------------------------------------ */

/* Lifecycle records waiting for the application: one entry per disk id, two
   kinds (StopRequest, DeviceRemoved) per entry. Four times the disk rows so
   successive generations of a reused handle fit without eviction.
   The row count is the wire limit from the shared protocol header: one fact,
   one definition. */
#define CONTROL_MAX_DISKS         YUMEDISK_MAX_DISKS
#define CONTROL_EVENT_PENDING_SIZE (CONTROL_MAX_DISKS * 4u)
#define CONTROL_DISK_ID_NONE      0xFFFFFFFFu

#define CONTROL_WATCHDOG_PERIOD_MS 10000u

/* KeQueryUnbiasedInterruptTime is in 100 ns units and does not advance while
   the system sleeps: 10 seconds of awake time. */
#define CONTROL_HEARTBEAT_TIMEOUT_100NS (10ull * 1000ull * 1000ull * 10ull)


/* Hardware id / device id written into every child PDO. */
#define CONTROL_CHILD_HARDWARE_ID L"YumeDisk\\SCSIAdapter"

/* ------------------------------------------------------------------ */
/* Enumerations                                                        */
/* ------------------------------------------------------------------ */

typedef enum _CONTROL_SESSION_STATE {
    ControlSessionInvalid = 0,
    ControlSessionActive,
    ControlSessionBroken,
    ControlSessionClosing,
    ControlSessionClosed
} CONTROL_SESSION_STATE;

/* Phase advances in one direction: Starting -> Configuring -> Ready ->
   (Stopping / EjectPending) -> Removing -> Free. Starting means the child has
   not settled; Configuring means the unit is configured and the watch/event
   submissions are being installed, and the row is not yet visible to other
   transactions. The removal order is fixed in close-invariants.md §2.1. */
typedef enum _CONTROL_DISK_PHASE {
    ControlDiskFree = 0,
    ControlDiskStarting,
    ControlDiskConfiguring,
    ControlDiskReady,
    ControlDiskStopping,
    ControlDiskEjectPending,
    ControlDiskRemoving
} CONTROL_DISK_PHASE;

typedef enum _CONTROL_STOP_KIND {
    ControlStopNone = 0,
    ControlStopCold,
    ControlStopEject,
    ControlStopExternal     /* adapter stopped without a command from us */
} CONTROL_STOP_KIND;

/*
 * 拆除流水线的入口。三条收尾路径只在这里不同，之后走同一张顺序表：
 * Cold 从停单元进入；Eject / External 进入时 SCSI 已经停掉单元，从等
 * SubmitRefs 进入（External 之后只有适配器还活着时才 Detach）。
 */
typedef enum _CONTROL_TEARDOWN_ENTRY {
    ControlTeardownCold = 0,
    ControlTeardownEject,
    ControlTeardownExternal
} CONTROL_TEARDOWN_ENTRY;

typedef enum _CONTROL_SLOT_KIND {
    ControlSlotReadBatch = 0,
    ControlSlotWriteBatch,
    ControlSlotCancel,
    ControlSlotEvent,
    ControlSlotWatch
} CONTROL_SLOT_KIND;

/* ------------------------------------------------------------------ */
/* Forward declarations                                                */
/* ------------------------------------------------------------------ */

typedef struct _CONTROL_DEVICE CONTROL_DEVICE, *PCONTROL_DEVICE;
typedef struct _CONTROL_SESSION CONTROL_SESSION, *PCONTROL_SESSION;
typedef struct _CONTROL_DISK CONTROL_DISK, *PCONTROL_DISK;
typedef struct _CONTROL_RUNTIME CONTROL_RUNTIME, *PCONTROL_RUNTIME;
typedef struct _CONTROL_SLOT CONTROL_SLOT, *PCONTROL_SLOT;

/* ------------------------------------------------------------------ */
/* Async slot owner                                                    */
/* ------------------------------------------------------------------ */

struct _CONTROL_SLOT {
    LIST_ENTRY Link;
    PCONTROL_RUNTIME Runtime;
    PCONTROL_SESSION Session;
    PCONTROL_DISK Disk;
    ULONG64 DiskGeneration;
    WDFREQUEST Request;
    ULONG64 Token;
    ULONG_PTR Information;
    CONTROL_SLOT_KIND Kind;

    /*
     * RuntimeLock. Submitted is published before the miniport call, so a
     * revocation never observes a half-filled slot; Settled makes the
     * completion claim exactly once no matter which path gets there first
     * (miniport callback, inline settle or close revocation).
     */
    BOOLEAN Submitted;
    BOOLEAN Settled;
};

/* ------------------------------------------------------------------ */
/* Transport runtime (RuntimeLock)                                     */
/* ------------------------------------------------------------------ */

typedef struct _CONTROL_RUNTIME {
    /*
     * RuntimeLock: the slot free list and the runtime's own state only.
     * Never held across a miniport call, a completion or a copy.
     */
    KSPIN_LOCK Lock;

    LIST_ENTRY FreeSlots;

    /*
     * RuntimeLock: every acquired slot, from ControlSlotAcquire until its
     * completion claim. Close revokes the entries still here after every
     * disk has stopped submitting; no new entry can appear behind it.
     */
    LIST_ENTRY ActiveSlots;

    /*
     * InFlightRequests counts synchronous commands; PendingSlots counts
     * endpoint submissions that have not been released yet. The close path
     * waits until both are zero; DrainedEvent is the only signal it needs.
     */
    volatile LONG InFlightRequests;
    volatile LONG PendingSlots;

    KEVENT DrainedEvent;

    volatile LONG64 NextToken;
} CONTROL_RUNTIME;

/* ------------------------------------------------------------------ */
/* Session pending lifecycle records (one entry per disk id)           */
/* ------------------------------------------------------------------ */

typedef struct _CONTROL_EVENT_PENDING_ENTRY {
    BOOLEAN Used;
    ULONG DiskId;
    BOOLEAN StopRequest;
    BOOLEAN DeviceRemoved;
    YUMEDISK_DISK_EVENT StopRecord;
    YUMEDISK_DISK_EVENT RemovedRecord;
} CONTROL_EVENT_PENDING_ENTRY;

/* ------------------------------------------------------------------ */
/* Per-disk node                                                       */
/* ------------------------------------------------------------------ */

struct _CONTROL_DISK {
    PCONTROL_SESSION Session;
    ULONG Id;
    ULONG64 Generation;
    CONTROL_DISK_PHASE Phase;
    CONTROL_STOP_KIND StopKind;
    ULONG EjectAttempt;

    /* CreateDisk.FriendlyName; applied to the system disk PDO when its
       device interface arrives, then cleared by release. */
    WCHAR FriendlyName[YUMEDISK_FRIENDLY_NAME_MAX_CHARS];
    BOOLEAN NamePending;

    /* Child device (PDO reported through the child list). */
    WDFDEVICE ChildDevice;
    PDEVICE_OBJECT ChildPdo;
    BOOLEAN ChildReported;
    BOOLEAN ChildMissing;
    BOOLEAN ChildGone;
    KEVENT ChildGoneEvent;

    /* Child start: settled by the child's own start report or by the child
       cleanup callback, never by a timeout. */
    BOOLEAN StartSettled;
    NTSTATUS StartStatus;
    KEVENT StartEvent;

    /* Miniport instance and control endpoint of this child adapter. The
       endpoint arrives in the child's start report (AdapterState); the row
       holds the storport device object reference from then until
       ControlMiniportClose. */
    /* Referenced storport device object; no file object is held. */
    PDEVICE_OBJECT MiniportDeviceObject;
    ULONG64 SubmitRoutine;
    ULONG64 MiniportContext;
    BOOLEAN EndpointAttached;

    /*
     * Endpoint submissions that are inside SubmitRoutine or still settling its
     * inline result right now. Every direct command, slot and synchronous
     * control alike, takes this reference. The removal path clears Phase first
     * and waits for SubmitRefs before it stops the unit (the sweep of the
     * system SRBs). Order is fixed in close-invariants.md §2.1.
     */
    volatile LONG SubmitRefs;
    KEVENT SubmitDoneEvent;

    /* UnitWatch (WatchUnitStop) token and its completion. */
    BOOLEAN WatchPending;
    NTSTATUS WatchStatus;
    KEVENT WatchEvent;

    /* Internal event submission: one outstanding per disk, written into a
       KMDF-owned record buffer. */
    PUCHAR EventBuffer;
    BOOLEAN EventArmed;
    ULONG64 EventSlotId;

    /*
     * PrepareReady handshake. SCSI pends an IOCTL after ConfigureUnit and the
     * create thread completes it after the CreateDisk response. The decision
     * is recorded once; the request may arrive before or after it.
     */
    WDFREQUEST PrepareRequest;
    BOOLEAN PrepareDecided;
    NTSTATUS PrepareDecision;
    /* Signaled when the request arrives or a definite result is recorded. The
       create thread waits on it after the CreateDisk response. */
    KEVENT PrepareArriveEvent;

    WDFWORKITEM FinalizeWorkItem;
};

/* ------------------------------------------------------------------ */
/* Session                                                             */
/* ------------------------------------------------------------------ */

struct _CONTROL_SESSION {
    /*
     * Lock: lifecycle state, the disk table, the session-wide event
     * submission and the event cache. Never held across a miniport call,
     * a PnP wait or a request completion.
     */
    KSPIN_LOCK Lock;

    CONTROL_SESSION_STATE State;
    ULONGLONG SessionId;
    WDFDEVICE Device;
    WDFFILEOBJECT FileObject;
    volatile LONG64 LastHeartbeat;

    WDFTIMER WatchdogTimer;
    WDFWORKITEM CloseWorkItem;
    KEVENT CloseDoneEvent;

    CONTROL_DISK Disks[CONTROL_MAX_DISKS];
    ULONG64 NextGeneration;

    /* Application event slot: one outstanding per session. */
    WDFREQUEST EventRequest;
    PVOID EventVa;
    ULONG EventCapacity;
    ULONG64 NextEventSlotId;

    CONTROL_EVENT_PENDING_ENTRY EventPending[CONTROL_EVENT_PENDING_SIZE];

    CONTROL_RUNTIME Runtime;

    /* Control-plane transactions in flight (create, remove, eject
       finalize). Close flips the state first and then waits for zero. */
    volatile LONG ControlOps;
    KEVENT ControlOpsDoneEvent;

    /* Start observer references: the work item holds one while it touches
       the table, the close path waits for zero before the context dies. */
    volatile LONG PollRefs;
    KEVENT PollDoneEvent;

    /* First failure seen by the close sweep; reported to the CLOSE caller. */
    NTSTATUS CloseFailure;
};

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CONTROL_SESSION, ControlGetSessionContext)

/* ------------------------------------------------------------------ */
/* Bus device                                                          */
/* ------------------------------------------------------------------ */

typedef struct _CONTROL_DEVICE {
    WDFDEVICE Device;
    WDFCHILDLIST ChildList;

    KSPIN_LOCK Lock;
    PCONTROL_SESSION Session;

    WDFWORKITEM StartWorkItem;
    KEVENT BusStartedEvent;
    BOOLEAN BusStarted;
    /* 应用会话的单占用预约；内核上报通道不参与。 */
    BOOLEAN SessionReserved;
    /* IoRegisterPlugPlayNotification(GUID_DEVINTERFACE_DISK) 句柄。 */
    PVOID DiskNotification;
} CONTROL_DEVICE, *PCONTROL_DEVICE;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CONTROL_DEVICE, ControlGetDeviceContext)

/* ------------------------------------------------------------------ */
/* Child identification and context                                    */
/* ------------------------------------------------------------------ */

typedef struct _CONTROL_CHILD_ID {
    WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER Header;
    ULONG DiskId;
    ULONG Reserved;
    ULONG64 Generation;
} CONTROL_CHILD_ID, *PCONTROL_CHILD_ID;

typedef struct _CONTROL_CHILD {
    PCONTROL_DEVICE Device;
    WDFDEVICE Child;
    ULONG DiskId;
    ULONG64 Generation;
} CONTROL_CHILD, *PCONTROL_CHILD;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CONTROL_CHILD, ControlGetChildContext)

/* Finalize work item context: names the disk generation the item belongs to. */
typedef struct _CONTROL_DISK_WORK {
    PCONTROL_DISK Disk;
    ULONG64 Generation;
} CONTROL_DISK_WORK, *PCONTROL_DISK_WORK;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CONTROL_DISK_WORK, ControlGetDiskWorkContext)

/* ------------------------------------------------------------------ */
/* core/memory.c                                                       */
/* ------------------------------------------------------------------ */

PVOID
ControlAllocate(
    _In_ SIZE_T Bytes,
    _In_ ULONG Tag);

VOID
ControlFree(
    _In_ PVOID Memory);

/* ------------------------------------------------------------------ */
/* control/message.c                                                   */
/* ------------------------------------------------------------------ */

PVOID
ControlMessageAllocate(
    _In_ ULONG MessageSize);

VOID
ControlMessageFree(
    _In_ PVOID Buffer);

PYUMEDISK_MESSAGE
ControlMessageAt(
    _In_ PVOID Buffer);

VOID
ControlMessageInit(
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ ULONG Command,
    _In_ ULONGLONG SessionId,
    _In_ ULONG DiskHandle,
    _In_ ULONG PayloadLength);

NTSTATUS
ControlMessageValidateEnvelope(
    _In_ const YUMEDISK_HEADER *Header,
    _In_ ULONG InputLength,
    _Out_ PULONG PayloadLength);

NTSTATUS
ControlMessageRetrieveOutputMapping(
    _In_ WDFREQUEST Request,
    _Out_ PVOID *SystemAddress,
    _Out_ PULONG Capacity);

/* ------------------------------------------------------------------ */
/* control/media/section.c                                             */
/* ------------------------------------------------------------------ */

NTSTATUS
ControlSectionReference(
    _In_ ULONG64 UserHandle,
    _In_ ULONGLONG DiskSizeBytes,
    _In_ BOOLEAN ReadOnly,
    _Out_ PVOID *SectionObject);

VOID
ControlSectionRelease(
    _In_ PVOID SectionObject);

/* ------------------------------------------------------------------ */
/* transport/miniport.c                                                */
/* ------------------------------------------------------------------ */

/* Releases the storport device object reference taken by the start report. */
VOID
ControlMiniportClose(
    _In_ PCONTROL_DISK Disk);

/* ------------------------------------------------------------------ */
/* transport/runtime.c                                                 */
/* ------------------------------------------------------------------ */

NTSTATUS
ControlRuntimeInitialize(
    _In_ PCONTROL_RUNTIME Runtime);

VOID
ControlRuntimeTeardown(
    _In_ PCONTROL_RUNTIME Runtime);

NTSTATUS
ControlRuntimeAdmitSlot(
    _In_ PCONTROL_SESSION Session);

VOID
ControlRuntimeReleaseSlot(
    _In_ PCONTROL_RUNTIME Runtime);

NTSTATUS
ControlRuntimeAdmitInFlight(
    _In_ PCONTROL_SESSION Session);

VOID
ControlRuntimeReleaseInFlight(
    _In_ PCONTROL_RUNTIME Runtime);

PCONTROL_SLOT
ControlSlotAcquire(
    _In_ PCONTROL_RUNTIME Runtime,
    _In_ ULONG64 Token);

VOID
ControlSlotReturn(
    _In_ PCONTROL_RUNTIME Runtime,
    _In_ PCONTROL_SLOT Slot);

/*
 * Close-side backstop: complete every active slot owner of this session with
 * STATUS_CANCELLED. Must run after every disk finished the teardown pipeline
 * (unit stopped, SubmitRefs drained, per-disk slots revoked), so no
 * miniport call can still be using a slot buffer. Idempotent with the
 * miniport's own sweep.
 */
VOID
ControlRuntimeRevokeSlots(
    _In_ PCONTROL_SESSION Session);

VOID
ControlRuntimeRevokeDiskSlots(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);

VOID
ControlRuntimeWaitDrained(
    _In_ PCONTROL_RUNTIME Runtime);

/* ------------------------------------------------------------------ */
/* transport/slot.c                                                    */
/* ------------------------------------------------------------------ */

NTSTATUS
ControlSlotSubmit(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ WDFREQUEST Request,
    _In_ PVOID MessageBuffer,
    _In_ ULONG MessageSize,
    _In_ CONTROL_SLOT_KIND Kind,
    _In_ ULONG_PTR Information);

NTSTATUS
ControlSlotSubmitWatch(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);

/*
 * 同步控制命令的直连提交：调用线程在 SubmitRoutine 内等到结果，占一次
 * SubmitRefs，不注册 completion token。Generation 是调用方找到盘行时记下的
 * 代次；阶段不在 PhaseMask 里、代次不符或端点未挂时返回
 * STATUS_DEVICE_NOT_READY，不回落 StorPort。返回 STATUS_PENDING 视为端点
 * 契约被破坏。
 */
NTSTATUS
ControlSlotSubmitControl(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ PVOID MessageBuffer,
    _In_ ULONG MessageSize,
    _In_ ULONG PhaseMask,
    _Out_ BOOLEAN *Submitted);

VOID
ControlSlotComplete(
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ LONG Status);

/* ------------------------------------------------------------------ */
/* session/session.c                                                   */
/* ------------------------------------------------------------------ */

NTSTATUS
ControlSessionOpen(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFDEVICE Device,
    _In_ WDFFILEOBJECT FileObject);

VOID
ControlSessionClose(
    _In_ PCONTROL_SESSION Session);

VOID
ControlSessionHeartbeat(
    _In_ PCONTROL_SESSION Session);

CONTROL_SESSION_STATE
ControlSessionGetState(
    _In_ PCONTROL_SESSION Session);

NTSTATUS
ControlSessionStateStatus(
    _In_ CONTROL_SESSION_STATE State);

ULONGLONG
ControlSessionGetId(
    _In_ PCONTROL_SESSION Session);

PCONTROL_DISK
ControlSessionFindDisk(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskHandle,
    _Out_opt_ PULONG64 Generation);

/*
 * Control-plane admission. The state is read, the operation is counted, the
 * state is read again; close flips the state first, so any operation that
 * slipped in releases its count and fails.
 */
NTSTATUS
ControlSessionBeginOp(
    _In_ PCONTROL_SESSION Session);

NTSTATUS
ControlSessionBeginTeardownOp(
    _In_ PCONTROL_SESSION Session);

VOID
ControlSessionEndOp(
    _In_ PCONTROL_SESSION Session);

VOID
ControlSessionWaitOps(
    _In_ PCONTROL_SESSION Session);

VOID
ControlSessionPostEventSlot(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input);

VOID
ControlSessionArmEvents(
    _In_ PCONTROL_SESSION Session);

VOID
ControlSessionDeliverEvent(
    _In_ PCONTROL_SESSION Session,
    _In_ const YUMEDISK_DISK_EVENT *Record);

/*
 * True when a lifecycle record for this disk id is still unconsumed. The
 * caller holds Session->Lock. Create uses it to reject a reused handle with
 * STATUS_DELETE_PENDING.
 */
BOOLEAN
ControlSessionPendingEventLocked(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskId);

/*
 * Commit point of a create: publishes Ready and, under the same lock, applies
 * a StopRequest cached while the row was Configuring and hands pending records
 * to the application slot. No other transaction can take the row in between.
 * Returns STATUS_DEVICE_NOT_READY when the row no longer belongs to this
 * generation or the child vanished.
 */
NTSTATUS
ControlSessionPublishReady(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);

/* Drops every pending record for this disk id; used when a create or an
   unpublished row goes away instead of publishing. */
VOID
ControlSessionDropPending(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskId);

VOID
ControlSessionNoteStopRequest(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ const YUMEDISK_DISK_EVENT *Record);

VOID
ControlSessionRemoveAllDisks(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ PVOID Output);

/* Completion entry points used by transport/slot.c. */
VOID
ControlSessionWatchComplete(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Status);

VOID
ControlSessionEventComplete(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Status);

/* ------------------------------------------------------------------ */
/* bus/bus.c                                                           */
/* ------------------------------------------------------------------ */

NTSTATUS
ControlBusInitialize(
    _In_ PCONTROL_DEVICE Device);

VOID
ControlBusTeardown(
    _In_ PCONTROL_DEVICE Device);

VOID
ControlBusStartWorkItem(
    _In_ PCONTROL_DEVICE Device);

NTSTATUS
ControlBusReportChild(
    _In_ PCONTROL_DEVICE Device,
    _In_ PCONTROL_DISK Disk);

VOID
ControlBusRemoveChild(
    _In_ PCONTROL_DEVICE Device,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);

VOID
ControlBusRemoveAllChildren(
    _In_ PCONTROL_DEVICE Device);

VOID
ControlBusChildCleanup(
    _In_ WDFOBJECT Object);

NTSTATUS
ControlEvtChildListCreateDevice(
    _In_ WDFCHILDLIST ChildList,
    _In_ PWDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER IdentificationDescription,
    _In_ PWDFDEVICE_INIT ChildInit);

/* ------------------------------------------------------------------ */
/* bus/disk.c                                                          */
/* ------------------------------------------------------------------ */

NTSTATUS
ControlDiskAllocate(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskId,
    _In_ ULONG64 Generation,
    _Out_ PCONTROL_DISK *Disk);

VOID
ControlDiskRelease(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);

/* Wait until no direct command is inside SubmitRoutine. PASSIVE only. */
VOID
ControlDiskWaitSubmits(
    _In_ PCONTROL_DISK Disk);

VOID
ControlDiskCreate(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ PVOID Output);

VOID
ControlDiskRemove(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ PVOID Output);

NTSTATUS
ControlDiskColdRemove(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ BOOLEAN AllowStarting);

VOID
ControlDiskFinalizeEject(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);

VOID
ControlDiskFinalizeExternal(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);

VOID
ControlDiskEmitDeviceRemoved(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);

/*
 * PrepareReady handshake (bus/disk.c). PrepareRecord stores the first decision
 * only; the create commit point calls it before publishing and calls
 * PrepareComplete after publishing (or with the failure status when the
 * commit fails), so SCSI is never released before the row is Ready.
 * PrepareResult is SCSI's failure notification: it records a decision only
 * when none exists yet. CancelPrepare keeps the close/rollback semantics of
 * recording a cancellation when nothing was decided and completing the
 * pending request.
 */
NTSTATUS
ControlDiskPrepareRecord(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Decision);

VOID
ControlDiskPrepareComplete(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Status);

VOID
ControlDiskCancelPrepare(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Decision);

VOID
ControlDiskPrepareArrive(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ WDFREQUEST Request);

NTSTATUS
ControlDiskForwardSync(
    _In_ PCONTROL_SESSION Session,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ ULONG InputSize,
    _In_ WDFREQUEST Request,
    _In_ PVOID Output);

PVOID
ControlDiskBuildForward(
    _In_ PCONTROL_SESSION Session,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ ULONG InputSize);

/* ------------------------------------------------------------------ */
/* control/ioctl.c                                                     */
/* ------------------------------------------------------------------ */

VOID
ControlEvtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode);

/* ------------------------------------------------------------------ */
/* device/device.c                                                     */
/* ------------------------------------------------------------------ */

NTSTATUS
ControlDeviceCreate(
    _In_ PWDFDEVICE_INIT DeviceInit,
    _Out_ WDFDEVICE *Device);

VOID
ControlEvtFileCreate(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _In_ WDFFILEOBJECT FileObject);

VOID
ControlEvtFileCleanup(
    _In_ WDFFILEOBJECT FileObject);

VOID
ControlEvtFileClose(
    _In_ WDFFILEOBJECT FileObject);

VOID
ControlEvtDeviceCleanup(
    _In_ WDFOBJECT Object);
