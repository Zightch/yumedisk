/*++
    bus/disk.c - per-disk node: transaction order, routing entry points and
    the single teardown pipeline.

    The node owns the child device, the adapter endpoint, the unit watch and
    the DeviceRemoved record it may generate. The session owns the table and
    the id; nothing here calls a sibling node. Every miniport call and every
    PnP wait runs outside the session lock. Every removal path (cold remove,
    create rollback, safe-eject finalize, external stop) enters
    ControlDiskTeardown; the order it runs is fixed in
    docs/protocols/driver-app/close-invariants.md §2.1.
--*/

#include "../control/message.h"
#include "../control/media/section.h"
#include "../core/defs.h"
#include "../core/memory.h"
#include "../session/session.h"
#include "../transport/miniport.h"
#include "../transport/runtime.h"
#include "../transport/slot.h"
#include "bus.h"
#include "disk.h"

/* 允许发起各控制命令的盘行阶段。端点未挂或阶段不在集合里时命令返回
   STATUS_DEVICE_NOT_READY，没有 StorPort 回落。 */
#define CONTROL_PHASE_CONFIGURING (1UL << ControlDiskConfiguring)
#define CONTROL_PHASE_APP_COMMAND \
    ((1UL << ControlDiskReady) | \
     (1UL << ControlDiskStopping) | \
     (1UL << ControlDiskEjectPending))
#define CONTROL_PHASE_REMOVING (1UL << ControlDiskRemoving)

NTSTATUS
ControlDiskAllocate(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskId,
    _In_ ULONG64 Generation,
    _Out_ PCONTROL_DISK *Disk)
{
    KIRQL oldIrql;
    ULONG index;
    PCONTROL_DISK disk = NULL;

    *Disk = NULL;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (Session->State != ControlSessionActive) {
        /*
         * Close may have flipped the state after BeginOp. Both this check and
         * the close wake-up scan run under the same lock, so a row is either
         * visible to that scan or refused here; it cannot start waiting for a
         * child that close will never wake.
         */
        CONTROL_SESSION_STATE state = Session->State;

        KeReleaseSpinLock(&Session->Lock, oldIrql);
        return ControlSessionStateStatus(state);
    }

    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        if ((Session->Disks[index].Phase != ControlDiskFree) &&
            (Session->Disks[index].Id == DiskId)) {
            /* The id is claimed atomically under this lock, so two creates
               of the same id cannot both win. */
            KeReleaseSpinLock(&Session->Lock, oldIrql);
            return STATUS_OBJECT_NAME_COLLISION;
        }
    }

    /*
     * An unconsumed lifecycle record for this id means the application has
     * not seen the previous generation go away; reusing the handle now would
     * race that delivery. A retryable code is part of the contract.
     */
    if (ControlSessionPendingEventLocked(Session, DiskId)) {
        KeReleaseSpinLock(&Session->Lock, oldIrql);
        return STATUS_DELETE_PENDING;
    }

    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        if (Session->Disks[index].Phase == ControlDiskFree) {
            disk = &Session->Disks[index];
            break;
        }
    }
    if (disk == NULL) {
        KeReleaseSpinLock(&Session->Lock, oldIrql);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    disk->Session = Session;
    disk->Id = DiskId;
    disk->Generation = (Generation != 0) ? Generation
                                         : (ULONG64)InterlockedIncrement64(
                                               (volatile LONG64 *)
                                               &Session->NextGeneration);
    disk->Phase = ControlDiskStarting;
    disk->StopKind = ControlStopNone;
    disk->EjectAttempt = 0;
    RtlZeroMemory(disk->FriendlyName, sizeof(disk->FriendlyName));
    disk->NamePending = FALSE;

    disk->ChildDevice = NULL;
    disk->ChildPdo = NULL;
    disk->ChildReported = FALSE;
    disk->ChildMissing = FALSE;
    disk->ChildGone = FALSE;

    disk->StartSettled = FALSE;
    disk->StartStatus = STATUS_PENDING;

    disk->MiniportDeviceObject = NULL;
    disk->SubmitRoutine = 0;
    disk->MiniportContext = 0;
    disk->EndpointAttached = FALSE;

    disk->WatchPending = FALSE;
    disk->WatchStatus = STATUS_PENDING;

    disk->SubmitRefs = 0;
    KeClearEvent(&disk->SubmitDoneEvent);

    disk->EventArmed = FALSE;
    disk->EventSlotId = 0;

    disk->PrepareRequest = NULL;
    disk->PrepareDecided = FALSE;
    disk->PrepareDecision = STATUS_PENDING;

    KeClearEvent(&disk->ChildGoneEvent);
    KeClearEvent(&disk->StartEvent);
    KeClearEvent(&disk->WatchEvent);
    KeClearEvent(&disk->PrepareArriveEvent);

    KeReleaseSpinLock(&Session->Lock, oldIrql);

    *Disk = disk;
    return STATUS_SUCCESS;
}

VOID
ControlDiskWaitSubmits(
    _In_ PCONTROL_DISK Disk)
{
    for (;;) {
        if (InterlockedCompareExchange(&Disk->SubmitRefs, 0, 0) == 0) {
            return;
        }
        KeClearEvent(&Disk->SubmitDoneEvent);
        if (InterlockedCompareExchange(&Disk->SubmitRefs, 0, 0) == 0) {
            return;
        }
        KeWaitForSingleObject(&Disk->SubmitDoneEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }
}

VOID
ControlDiskRelease(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    PCONTROL_SESSION session;
    WDFREQUEST prepare = NULL;
    KIRQL oldIrql;

    session = Disk->Session;
    if (session == NULL) {
        return;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if ((Disk->Generation != Generation) || (Generation == 0)) {
        /* A rollback or finalizer from an earlier instance must not clear a
           row that a new create already owns. */
        KeReleaseSpinLock(&session->Lock, oldIrql);
        return;
    }

    /* Every teardown path cancels the handshake before releasing; take a
       leftover request out here so the row never hides a pended IOCTL. */
    prepare = Disk->PrepareRequest;
    Disk->PrepareRequest = NULL;

    Disk->Phase = ControlDiskFree;
    /*
     * Invalidate the identity: a completion that captured the previous
     * generation must be discarded even before the row is reused.
     */
    Disk->Generation = 0;
    Disk->StopKind = ControlStopNone;
    Disk->ChildDevice = NULL;
    Disk->ChildPdo = NULL;
    Disk->ChildReported = FALSE;
    Disk->ChildMissing = FALSE;
    Disk->ChildGone = FALSE;
    Disk->StartSettled = FALSE;
    Disk->MiniportDeviceObject = NULL;
    Disk->SubmitRoutine = 0;
    Disk->MiniportContext = 0;
    Disk->EndpointAttached = FALSE;
    Disk->WatchPending = FALSE;
    Disk->EventArmed = FALSE;
    Disk->PrepareDecided = FALSE;
    Disk->PrepareDecision = STATUS_PENDING;
    RtlZeroMemory(Disk->FriendlyName, sizeof(Disk->FriendlyName));
    Disk->NamePending = FALSE;
    KeReleaseSpinLock(&session->Lock, oldIrql);

    if (prepare != NULL) {
        WdfRequestComplete(prepare, STATUS_CANCELLED);
    }

    /* The released row may have left a cached lifecycle record (published
       create failure); a waiting application slot must see it now. */
    ControlSessionDeliverReleasedPending(session);

    /* No create may keep waiting on a row that no longer exists. */
    KeSetEvent(&Disk->PrepareArriveEvent, IO_NO_INCREMENT, FALSE);
}

VOID
ControlDiskEmitDeviceRemoved(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    PCONTROL_SESSION session;
    YUMEDISK_DISK_EVENT record;
    ULONG diskId = 0;
    KIRQL oldIrql;

    session = Disk->Session;
    if (session == NULL) {
        return;
    }

    /*
     * The caller may have lost the row while it waited: a released or reused
     * row must not emit an event for its successor. The check and the id
     * snapshot share the lock; the id is captured so the record cannot follow
     * a reused row either.
     */
    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if ((Disk->Generation != Generation) ||
        (Disk->Phase == ControlDiskFree)) {
        KeReleaseSpinLock(&session->Lock, oldIrql);
        return;
    }
    diskId = Disk->Id;
    KeReleaseSpinLock(&session->Lock, oldIrql);

    RtlZeroMemory(&record, sizeof(record));
    record.EventKind = (UINT32)YumeDiskDiskEventDeviceRemoved;
    record.Flags = 0;
    record.Status = STATUS_SUCCESS;
    record.DiskHandle = diskId;

    ControlSessionDeliverEvent(session, &record);
}

/* ------------------------------------------------------------------ */
/* PrepareReady handshake                                              */
/* ------------------------------------------------------------------ */

static
VOID
ControlDiskCompletePrepare(
    _In_opt_ WDFREQUEST Request,
    _In_ NTSTATUS Status)
{
    if (Request != NULL) {
        WdfRequestComplete(Request, Status);
    }
}

/*
 * Record the create's decision without completing the pending request. The
 * commit point records first, publishes the row, and only then releases SCSI
 * (see ControlDiskPrepareComplete). The first decision wins; a later
 * conflicting decision (close cancelling the handshake) leaves the stored one.
 * Returns STATUS_SUCCESS only when the stored decision equals the requested
 * one and the row still belongs to this generation.
 */
NTSTATUS
ControlDiskPrepareRecord(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Decision)
{
    PCONTROL_SESSION session = Disk->Session;
    KIRQL oldIrql;
    NTSTATUS result = STATUS_DEVICE_NOT_READY;

    if (session == NULL) {
        return result;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if ((Disk->Generation == Generation) &&
        (Disk->Phase == ControlDiskConfiguring) &&
        !Disk->ChildGone) {
        if (!Disk->PrepareDecided) {
            Disk->PrepareDecided = TRUE;
            Disk->PrepareDecision = Decision;
        }
        if (Disk->PrepareDecision == Decision) {
            result = STATUS_SUCCESS;
        }
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);

    return result;
}

/*
 * Complete the pending PrepareReady request, if any, with Status. Used by the
 * create commit point after publishing (success) and by its failure branch
 * (failure), so the row never keeps a pended IOCTL.
 */
VOID
ControlDiskPrepareComplete(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Status)
{
    PCONTROL_SESSION session = Disk->Session;
    WDFREQUEST request = NULL;
    KIRQL oldIrql;

    if (session == NULL) {
        return;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if (Disk->Generation == Generation) {
        request = Disk->PrepareRequest;
        Disk->PrepareRequest = NULL;
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);

    ControlDiskCompletePrepare(request, Status);
}

/*
 * Teardown path: record a cancellation if nothing was decided and complete a
 * pended request. Works on any non-free row because the caller already
 * claimed it for removal.
 */
VOID
ControlDiskCancelPrepare(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Decision)
{
    PCONTROL_SESSION session = Disk->Session;
    WDFREQUEST request = NULL;
    NTSTATUS completeStatus = Decision;
    KIRQL oldIrql;

    if (session == NULL) {
        return;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if ((Disk->Generation == Generation) &&
        (Disk->Phase != ControlDiskFree)) {
        if (Disk->PrepareDecided) {
            /* Keep the decision the create already made. */
            completeStatus = Disk->PrepareDecision;
        } else {
            Disk->PrepareDecided = TRUE;
            Disk->PrepareDecision = Decision;
        }
        request = Disk->PrepareRequest;
        Disk->PrepareRequest = NULL;
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);

    ControlDiskCompletePrepare(request, completeStatus);
    KeSetEvent(&Disk->PrepareArriveEvent, IO_NO_INCREMENT, FALSE);
}

/* SCSI's PrepareReady IOCTL: store it until the create decides. */
VOID
ControlDiskPrepareArrive(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ WDFREQUEST Request)
{
    KIRQL oldIrql;
    NTSTATUS status = STATUS_PENDING;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if ((Disk->Generation != Generation) ||
        Disk->ChildGone ||
        (Session->State != ControlSessionActive)) {
        /* A stale or closed row never publishes; the request must not stay
           pended on it. */
        status = STATUS_CANCELLED;
    } else if (Disk->PrepareDecided) {
        status = Disk->PrepareDecision;
    } else if (Disk->Phase != ControlDiskConfiguring) {
        status = STATUS_CANCELLED;
    } else if (Disk->PrepareRequest != NULL) {
        status = STATUS_DEVICE_BUSY;
    } else {
        Disk->PrepareRequest = Request;
        status = STATUS_PENDING;
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (status != STATUS_PENDING) {
        WdfRequestComplete(Request, status);
    }

    /* Wake the create: the request is parked, or this arrival already has a
       definite result. */
    KeSetEvent(&Disk->PrepareArriveEvent, IO_NO_INCREMENT, FALSE);
}

static
NTSTATUS
ControlDiskSubmitCommand(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ ULONG Command,
    _In_opt_ const VOID *Payload,
    _In_ ULONG PayloadLength,
    _In_ ULONG PhaseMask)
{
    PVOID buffer;
    PYUMEDISK_MESSAGE message;
    ULONG messageSize;
    BOOLEAN submitted = FALSE;
    NTSTATUS status;

    messageSize = (ULONG)YUMEDISK_MESSAGE_BASE_SIZE + PayloadLength;
    buffer = ControlMessageAllocate(messageSize);
    if (buffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    message = ControlMessageAt(buffer);
    ControlMessageInit(message,
                       messageSize,
                       Command,
                       ControlSessionGetId(Session),
                       0,
                       PayloadLength);
    if (PayloadLength != 0) {
        RtlCopyMemory(message->Payload, Payload, PayloadLength);
    }

    status = ControlSlotSubmitControl(Session,
                                      Disk,
                                      Generation,
                                      buffer,
                                      messageSize,
                                      PhaseMask,
                                      &submitted);
    ControlMessageFree(buffer);

    if (!submitted) {
        /* 端点未挂或盘行阶段不允许：返回明确状态，不回落 StorPort。 */
        return STATUS_DEVICE_NOT_READY;
    }

    return status;
}

static
NTSTATUS
ControlDiskConfigureUnit(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ const YUMEDISK_CREATE_DISK *Create,
    _In_ BOOLEAN Page,
    _In_ PVOID Section)
{
    YUMEDISK_CONFIGURE_UNIT unit;

    if (Disk->Session == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    RtlZeroMemory(&unit, sizeof(unit));
    unit.Flags = Page ? YUMEDISK_CONFIGURE_UNIT_FLAG_PAGE : 0;
    unit.SectorSize = Create->SectorSize;
    unit.ReadOnly = (Create->ReadOnly != 0) ? 1 : 0;
    /* The miniport stamps this into read slot events and write slot
       headers; the application validates it against its own handle. */
    unit.DiskHandle = Disk->Id;
    unit.SectorCount = Create->SectorCount;
    unit.DiskSizeBytes = Create->DiskSizeBytes;
    /* The slot path forwards zero even when the application passed a
       section it did not declare as the page path. */
    unit.MediaSection = Page ? (ULONGLONG)(ULONG_PTR)Section : 0;

    return ControlDiskSubmitCommand(Disk->Session,
                                    Disk,
                                    Generation,
                                    YumeDiskCommandConfigureUnit,
                                    &unit,
                                    (ULONG)sizeof(unit),
                                    CONTROL_PHASE_CONFIGURING);
}

static
NTSTATUS
ControlDiskRemoveUnit(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    YUMEDISK_REMOVE_UNIT unit;

    if (Disk->Session == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    RtlZeroMemory(&unit, sizeof(unit));
    unit.Flags = 0;

    /*
     * RemoveUnit must not sit behind the system SRBs it is about to sweep.
     * The attached endpoint runs the teardown synchronously on this thread;
     * there is no StorPort fallback.
     */
    return ControlDiskSubmitCommand(Disk->Session,
                                    Disk,
                                    Generation,
                                    YumeDiskCommandRemoveUnit,
                                    &unit,
                                    (ULONG)sizeof(unit),
                                    CONTROL_PHASE_REMOVING);
}

static
NTSTATUS
ControlDiskDetachUnit(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    YUMEDISK_CONTROL_ENDPOINT endpoint;
    NTSTATUS status;

    if (Disk->Session == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    RtlZeroMemory(&endpoint, sizeof(endpoint));
    endpoint.Version = YUMEDISK_CONTROL_ENDPOINT_VERSION;
    endpoint.Size = (ULONG)sizeof(endpoint);

    /*
     * 撤端点必须在释放 storport 设备对象引用之前：SCSI 在这里关闭事件通道，
     * 完成挂起提交。单元已经由 RemoveUnit / PnP / 适配器停止收尾。
     *
     * 端点已经由子设备清理摘掉时，Detach 幂等成功：当中没有 StorPort 回落，
     * 也不把“已经不存在”当成拆除失败。
     */
    status = ControlDiskSubmitCommand(Disk->Session,
                                      Disk,
                                      Generation,
                                      YumeDiskCommandDetachControl,
                                      &endpoint,
                                      (ULONG)sizeof(endpoint),
                                      CONTROL_PHASE_REMOVING);
    return (status == STATUS_DEVICE_NOT_READY) ? STATUS_SUCCESS : status;
}

PVOID
ControlDiskBuildForward(
    _In_ PCONTROL_SESSION Session,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ ULONG InputSize)
{
    PVOID buffer;
    PYUMEDISK_MESSAGE message;

    buffer = ControlMessageAllocate(InputSize);
    if (buffer == NULL) {
        return NULL;
    }

    message = ControlMessageAt(buffer);
    message->Header = Input->Header;
    message->Header.Status = 0;
    message->Header.Reserved0 = 0;
    message->Header.Reserved1 = 0;
    message->Header.SessionId = ControlSessionGetId(Session);
    /* The miniport only ever sees the adapter-local target. */
    message->Header.DiskHandle = 0;

    if (Input->Header.PayloadLength != 0) {
        RtlCopyMemory(message->Payload,
                      Input->Payload,
                      Input->Header.PayloadLength);
    }

    return buffer;
}

NTSTATUS
ControlDiskForwardSync(
    _In_ PCONTROL_SESSION Session,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ ULONG InputSize,
    _In_ WDFREQUEST Request,
    _In_ PVOID Output)
{
    PCONTROL_DISK disk;
    PVOID buffer;
    ULONG64 generation = 0;
    BOOLEAN submitted = FALSE;
    NTSTATUS status;

    status = ControlRuntimeAdmitInFlight(Session);
    if (!NT_SUCCESS(status)) {
        ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
        return status;
    }

    disk = ControlSessionFindDisk(Session,
                                  Input->Header.DiskHandle,
                                  &generation);
    if (disk == NULL) {
        ControlRuntimeReleaseInFlight(&Session->Runtime);
        ControlMessageCompleteShort(Session,
                                    Request,
                                    Input,
                                    Output,
                                    TRUE,
                                    STATUS_NOT_FOUND);
        return STATUS_NOT_FOUND;
    }

    buffer = ControlDiskBuildForward(Session, Input, InputSize);
    if (buffer == NULL) {
        ControlRuntimeReleaseInFlight(&Session->Runtime);
        ControlMessageCompleteShort(Session,
                                    Request,
                                    Input,
                                    Output,
                                    TRUE,
                                    STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /*
     * 直连提交，端点未挂或盘行阶段不允许时返回明确状态；没有 StorPort
     * 回落。InFlightRequests 覆盖整次同步命令，关闭路径等它归零。
     */
    status = ControlSlotSubmitControl(Session,
                                      disk,
                                      generation,
                                      buffer,
                                      InputSize,
                                      CONTROL_PHASE_APP_COMMAND,
                                      &submitted);
    ControlMessageFree(buffer);
    ControlRuntimeReleaseInFlight(&Session->Runtime);

    if (!submitted) {
        status = STATUS_DEVICE_NOT_READY;
    }

    ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
    return status;
}

/* ------------------------------------------------------------------ */
/* Teardown pipeline                                                   */
/* ------------------------------------------------------------------ */

/*
 * 拆除只有这一条流水线，顺序固定（单一来源：
 * docs/protocols/driver-app/close-invariants.md §2.1）：
 *
 *   等 SubmitRefs -> 停单元(直连，sweep 系统 SRB)
 *   -> 撤销本盘槽 -> Detach(直连) -> 关闭端点(释放设备对象引用)
 *   -> DeviceRemoved -> 移除子设备 -> 等子设备消失 -> 释放盘行
 *
 * 认领（盘行置 Removing）由入口完成。各收尾路径只保留"从哪一步进入"的
 * 差别：
 *   ControlTeardownCold      从停单元进入；从未发布的盘行丢弃缓存记录。
 *   ControlTeardownEject     Ak ack 之后进入：SCSI 已经停掉单元，跳过停单元。
 *   ControlTeardownExternal  SCSI 已经自行停掉单元，跳过停单元。
 *
 * 推进方：
 *   SubmitRefs  关门之后仍在 SubmitRoutine 里的调用自己释放；所有直连命令
 *               都经过这里，没有单独的同步 IOCTL 引用。
 *   WatchEvent  停单元在同一线程内完成 UnitWatch 时 signal。
 *   本盘槽      ControlSlotFinish（撤销、miniport 回调、内联结算共用）。
 *   子设备消失  PnP 子设备清理回调置 ChildGoneEvent。
 */
static
NTSTATUS
ControlDiskTeardown(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ CONTROL_TEARDOWN_ENTRY Entry,
    _In_ BOOLEAN Unpublished)
{
    PCONTROL_DEVICE device;
    BOOLEAN attached;
    BOOLEAN childGone;
    BOOLEAN watchPending;
    BOOLEAN childDevice;
    ULONG diskId;
    NTSTATUS firstFailure = STATUS_SUCCESS;
    NTSTATUS status;
    KIRQL oldIrql;

    device = ControlGetDeviceContext(Session->Device);

    /*
     * 1. 认领已经把盘行置为 Removing；所有直连命令的准入都要求
     *    Configuring/Ready/Stopping/EjectPending，之后不会再有新调用进入。
     *    这里等的是认领之前已经进入 SubmitRoutine 的调用自己退出。
     */
    ControlDiskWaitSubmits(Disk);

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    attached = Disk->EndpointAttached && (Disk->MiniportDeviceObject != NULL);
    childGone = Disk->ChildGone;
    watchPending = Disk->WatchPending && !childGone;
    childDevice = (Disk->ChildDevice != NULL);
    diskId = Disk->Id;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    /*
     * 2. 停单元直连 SubmitRoutine：同一把单元锁里置 Removing 并 sweep 读/写
     *    队列，系统 SRB 以 CANCELLED 完成。eject/external 进入时单元已经停掉。
     */
    if ((Entry == ControlTeardownCold) && attached) {
        status = ControlDiskRemoveUnit(Disk, Generation);
        if (NT_SUCCESS(firstFailure) && !NT_SUCCESS(status)) {
            firstFailure = status;
        }
    }

    if ((Entry == ControlTeardownCold) && watchPending) {
        /* RemoveUnit 在同一线程里完成 UnitWatch，这里不会阻塞。 */
        KeWaitForSingleObject(&Disk->WatchEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }

    /* 3. 停单元之后 miniport 不会再写本盘的槽缓冲。 */
    ControlRuntimeRevokeDiskSlots(Session, Disk, Generation);

    /*
     * 4. Detach 直连 SubmitRoutine：SCSI 撤端点并关闭事件通道，完成挂起的
     *    事件提交。它必须在关闭端点之前：直连调用靠 KMDF 持有的设备对象
     *    引用保证 SCSI 驱动映像没有卸载。外部停止时适配器已经随子设备一起
     *    移除（ChildGone，端点已由清理回调标记为未挂），没有可以 Detach 的
     *    端点。
     */
    if (attached && !childGone) {
        status = ControlDiskDetachUnit(Disk, Generation);
        if (NT_SUCCESS(firstFailure) && !NT_SUCCESS(status)) {
            firstFailure = status;
        }
    }

    /* 5. 关闭端点：释放设备对象引用。 */
    ControlMiniportClose(Disk);

    /* 6. 弹出与外部停止先让应用看到移除，再拆子设备。 */
    if (Entry != ControlTeardownCold) {
        ControlDiskEmitDeviceRemoved(Disk, Generation);
    }

    /* 7. 标记子设备缺失，由 PnP 推进移除。 */
    ControlBusRemoveChild(device, Disk, Generation);

    /* 8. 只有实例化过的子设备才有清理回调；由它 signal ChildGoneEvent。 */
    if (childDevice) {
        KeWaitForSingleObject(&Disk->ChildGoneEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }

    /* 10. 从未发布的盘行不会交付缓存记录，丢弃它们。 */
    if (Unpublished) {
        ControlSessionDropPending(Session, diskId);
    }

    /* 11. 释放盘行。 */
    ControlDiskRelease(Disk, Generation);

    return firstFailure;
}

/*
 * 建盘失败回滚：先取消 PrepareReady 握手，再按冷拔入口认领并走同一条
 * 流水线。Published 表示 CreateDisk 响应已经发出（可能已经交付
 * DeviceRemoved）；未发布的盘行在流水线末尾丢弃缓存记录。
 */
static
VOID
ControlDiskRollback(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ BOOLEAN Published)
{
    BOOLEAN owns;
    KIRQL oldIrql;

    /* A create still waiting for PrepareReady must not outlive the rollback. */
    ControlDiskCancelPrepare(Disk, Generation, STATUS_CANCELLED);

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    owns = (Disk->Generation == Generation) &&
           (Disk->Phase != ControlDiskFree);
    if (owns) {
        /* 与冷拔同一个认领：此后不会再有新的端点提交或同步 IOCTL。 */
        Disk->Phase = ControlDiskRemoving;
        Disk->StopKind = ControlStopCold;
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (!owns) {
        return;
    }

    (VOID)ControlDiskTeardown(Session,
                              Disk,
                              Generation,
                              ControlTeardownCold,
                              (BOOLEAN)!Published);
}

VOID
ControlDiskCreate(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ PVOID Output)
{
    PCONTROL_DEVICE device;
    PYUMEDISK_CREATE_DISK create;
    PCONTROL_DISK disk = NULL;
    PVOID section = NULL;
    ULONG64 generation;
    BOOLEAN page;
    BOOLEAN settled;
    BOOLEAN owned;
    NTSTATUS startStatus;
    NTSTATUS status;
    KIRQL oldIrql;

    device = ControlGetDeviceContext(Session->Device);

    if (Input->Header.PayloadLength != sizeof(YUMEDISK_CREATE_DISK)) {
        ControlMessageCompleteShort(Session,
                                    Request,
                                    Input,
                                    Output,
                                    TRUE,
                                    STATUS_INVALID_PARAMETER);
        return;
    }

    create = (PYUMEDISK_CREATE_DISK)Input->Payload;

    if (Input->Header.DiskHandle == 0) {
        ControlMessageCompleteShort(Session,
                                    Request,
                                    Input,
                                    Output,
                                    TRUE,
                                    STATUS_INVALID_PARAMETER);
        return;
    }

    if ((create->SectorSize == 0) || (create->SectorCount == 0) ||
        (create->DiskSizeBytes == 0) ||
        (create->SectorCount >
         (MAXULONG64 / (ULONGLONG)create->SectorSize)) ||
        (create->DiskSizeBytes !=
         (create->SectorCount * (ULONGLONG)create->SectorSize))) {
        ControlMessageCompleteShort(Session,
                                    Request,
                                    Input,
                                    Output,
                                    TRUE,
                                    STATUS_INVALID_PARAMETER);
        return;
    }

    {
        ULONG nameIndex;
        BOOLEAN terminated = FALSE;

        for (nameIndex = 0;
             nameIndex < YUMEDISK_FRIENDLY_NAME_MAX_CHARS;
             nameIndex++) {
            if (create->FriendlyName[nameIndex] == L'\0') {
                terminated = TRUE;
                break;
            }
        }
        if (!terminated) {
            ControlMessageCompleteShort(Session,
                                        Request,
                                        Input,
                                        Output,
                                        TRUE,
                                        STATUS_INVALID_PARAMETER);
            return;
        }
    }

    page = ((create->Flags & YUMEDISK_CREATE_DISK_FLAG_PAGE) != 0);

    status = ControlSessionBeginOp(Session);
    if (!NT_SUCCESS(status)) {
        ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
        return;
    }

    if (ControlSessionFindDisk(Session, Input->Header.DiskHandle, NULL) != NULL) {
        ControlSessionEndOp(Session);
        ControlMessageCompleteShort(Session,
                                    Request,
                                    Input,
                                    Output,
                                    TRUE,
                                    STATUS_OBJECT_NAME_COLLISION);
        return;
    }

    if (page) {
        status = ControlSectionReference(create->MediaSection,
                                         create->DiskSizeBytes,
                                         (BOOLEAN)(create->ReadOnly != 0),
                                         &section);
        if (!NT_SUCCESS(status)) {
            ControlSessionEndOp(Session);
            ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
            return;
        }
    }

    status = ControlDiskAllocate(Session,
                                 Input->Header.DiskHandle,
                                 0,
                                 &disk);
    if (!NT_SUCCESS(status)) {
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
        return;
    }

    /* The owner token of this create transaction. Every rollback, release and
       completion compares it; a reused row cannot absorb this instance. */
    generation = disk->Generation;

    /*
     * 名字在报告子设备之前放进盘行：磁盘接口只会在 ConfigureUnit 之后
     * 出现，通知回调按 id + generation 找到这一行。空名字不挂。
     */
    RtlZeroMemory(disk->FriendlyName, sizeof(disk->FriendlyName));
    disk->NamePending = FALSE;
    if (create->FriendlyName[0] != L'\0') {
        ULONG nameIndex;

        for (nameIndex = 0;
             nameIndex < (YUMEDISK_FRIENDLY_NAME_MAX_CHARS - 1u);
             nameIndex++) {
            if (create->FriendlyName[nameIndex] == L'\0') {
                break;
            }
            disk->FriendlyName[nameIndex] = create->FriendlyName[nameIndex];
        }
        disk->FriendlyName[nameIndex] = L'\0';
        disk->NamePending = (nameIndex != 0);
    }

    /* Reporting is only valid after the bus start work item has run. */
    ControlBusWaitStarted(device);

    status = ControlBusReportChild(device, disk);
    if (!NT_SUCCESS(status)) {
        ControlDiskRollback(Session, disk, generation, FALSE);
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
        return;
    }

    /* No deadline: the child terminal state is delivered by PnP through the
       observer work item or the child cleanup callback. Close also settles
       this wait by failing the start. */
    KeWaitForSingleObject(&disk->StartEvent,
                          Executive,
                          KernelMode,
                          FALSE,
                          NULL);

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    settled = disk->StartSettled;
    startStatus = disk->StartStatus;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (!settled || !NT_SUCCESS(startStatus)) {
        status = settled ? startStatus : STATUS_DEVICE_NOT_READY;
        ControlDiskRollback(Session, disk, generation, FALSE);
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
        return;
    }

    /*
     * Endpoint ownership: the child's start report already installed the
     * SubmitRoutine and the device object reference. This transaction only
     * confirms the row still carries them; there is no attach handshake and
     * no version check here.
     */
    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    owned = (disk->Generation == generation) &&
            (disk->Phase == ControlDiskConfiguring) &&
            !disk->ChildGone &&
            disk->EndpointAttached &&
            (disk->SubmitRoutine != 0) &&
            (disk->MiniportContext != 0);
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (!owned) {
        status = STATUS_DEVICE_NOT_READY;
        ControlDiskRollback(Session, disk, generation, FALSE);
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
        return;
    }

    status = ControlDiskConfigureUnit(disk, generation, create, page, section);
    if (!NT_SUCCESS(status)) {
        ControlDiskRollback(Session, disk, generation, FALSE);
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
        return;
    }

    /*
     * The child start report already moved the row to Configuring. Verify the
     * row still belongs to this create before installing the watch; the unit
     * is Preparing until PrepareReady succeeds.
     */
    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    owned = (disk->Generation == generation) &&
            (disk->Phase == ControlDiskConfiguring) &&
            !disk->ChildGone;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (!owned) {
        status = STATUS_DEVICE_NOT_READY;
        ControlDiskRollback(Session, disk, generation, FALSE);
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
        return;
    }

    status = ControlSlotSubmitWatch(Session, disk, generation);
    if (!NT_SUCCESS(status)) {
        ControlDiskRollback(Session, disk, generation, FALSE);
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
        return;
    }

    ControlSessionArmEvents(Session);

    /*
     * The CreateDisk response goes out before the unit is published: the
     * application gets the handle while SCSI is still Preparing.
     */
    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    owned = (disk->Generation == generation) &&
            (disk->Phase == ControlDiskConfiguring) &&
            !disk->ChildGone;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (!owned) {
        status = STATUS_DEVICE_NOT_READY;
        ControlDiskRollback(Session, disk, generation, FALSE);
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
        return;
    }

    ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, STATUS_SUCCESS);

    /*
     * Wait for SCSI's PrepareReady request (or a definite failure result).
     * Close, child loss, rollback and row release all record their state under
     * Session->Lock and signal this event, so the state check below cannot
     * miss a producer; a spurious signal only re-waits. No timeout is used.
     */
    for (;;) {
        BOOLEAN arrived;

        KeAcquireSpinLock(&Session->Lock, &oldIrql);
        arrived = (disk->Generation != generation) ||
                  disk->PrepareDecided ||
                  (disk->PrepareRequest != NULL) ||
                  disk->ChildGone ||
                  (disk->Phase != ControlDiskConfiguring);
        if (!arrived) {
            KeClearEvent(&disk->PrepareArriveEvent);
        }
        KeReleaseSpinLock(&Session->Lock, oldIrql);

        if (arrived) {
            break;
        }

        KeWaitForSingleObject(&disk->PrepareArriveEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }

    /*
     * Commit point, in this order:
     *   1. record the success decision without releasing SCSI,
     *   2. publish Ready and deliver records cached while Configuring,
     *   3. only then complete PrepareReady with the recorded decision.
     *
     * SCSI's prepare worker advances the unit to Ready and fires a bus change
     * on this completion, so releasing it before the row is published would
     * let a concurrent removal run ahead of the create. A conflict (close
     * cancelled the handshake, child vanished, SCSI reported a failure) fails
     * the prepare request and the published create: the application already
     * has the handle, so it must see DeviceRemoved.
     */
    status = ControlDiskPrepareRecord(disk, generation, STATUS_SUCCESS);
    if (NT_SUCCESS(status)) {
        status = ControlSessionPublishReady(Session, disk, generation);
    }
    if (!NT_SUCCESS(status)) {
        ControlDiskPrepareComplete(disk, generation, status);
        ControlDiskEmitDeviceRemoved(disk, generation);
        ControlDiskRollback(Session, disk, generation, TRUE);
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        return;
    }

    ControlDiskPrepareComplete(disk, generation, STATUS_SUCCESS);

    ControlSectionRelease(section);
    ControlSessionEndOp(Session);
}

NTSTATUS
ControlDiskColdRemove(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ BOOLEAN AllowStarting)
{
    PCONTROL_SESSION session;
    CONTROL_DISK_PHASE phase;
    CONTROL_STOP_KIND stopKind;
    BOOLEAN unpublished;
    KIRQL oldIrql;

    session = Disk->Session;
    if (session == NULL) {
        return STATUS_NOT_FOUND;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    phase = Disk->Phase;
    stopKind = Disk->StopKind;

    if ((Disk->Generation != Generation) || (phase == ControlDiskFree)) {
        KeReleaseSpinLock(&session->Lock, oldIrql);
        return STATUS_NOT_FOUND;
    }

    /*
     * The claim is the serialization point: one cold removal per row, and
     * only a published row (or the close sweep, which passes AllowStarting
     * and takes any non-Free row) can be taken. Starting/Configuring rows
     * belong to their create transaction.
     */
    if (!AllowStarting &&
        ((phase == ControlDiskRemoving) ||
         ((phase == ControlDiskStopping) && (stopKind == ControlStopCold)) ||
         (phase == ControlDiskStarting) ||
         (phase == ControlDiskConfiguring))) {
        KeReleaseSpinLock(&session->Lock, oldIrql);
        return STATUS_DEVICE_BUSY;
    }

    Disk->Phase = ControlDiskRemoving;
    Disk->StopKind = ControlStopCold;
    unpublished = (phase == ControlDiskStarting) ||
                  (phase == ControlDiskConfiguring);
    KeReleaseSpinLock(&session->Lock, oldIrql);

    /*
     * A create still waiting for PrepareReady must not outlive the removal.
     * The row is claimed now, so this cannot cancel a handshake that another
     * transaction still owns.
     */
    ControlDiskCancelPrepare(Disk, Generation, STATUS_CANCELLED);

    return ControlDiskTeardown(session,
                               Disk,
                               Generation,
                               ControlTeardownCold,
                               unpublished);
}

VOID
ControlDiskRemove(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ PVOID Output)
{
    PYUMEDISK_REMOVE_DISK remove;
    PCONTROL_DISK disk;
    ULONG64 generation;
    NTSTATUS status;

    if (Input->Header.PayloadLength < sizeof(YUMEDISK_REMOVE_DISK)) {
        ControlMessageCompleteShort(Session,
                                    Request,
                                    Input,
                                    Output,
                                    TRUE,
                                    STATUS_INVALID_PARAMETER);
        return;
    }

    remove = (PYUMEDISK_REMOVE_DISK)Input->Payload;
    if ((Input->Header.DiskHandle == 0) ||
        (Input->Header.DiskHandle != remove->DiskHandle)) {
        ControlMessageCompleteShort(Session,
                                    Request,
                                    Input,
                                    Output,
                                    TRUE,
                                    STATUS_INVALID_PARAMETER);
        return;
    }

    status = ControlSessionBeginOp(Session);
    if (!NT_SUCCESS(status)) {
        ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
        return;
    }

    disk = ControlSessionFindDisk(Session, remove->DiskHandle, &generation);
    if (disk == NULL) {
        ControlSessionEndOp(Session);
        ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, STATUS_NOT_FOUND);
        return;
    }

    /*
     * A Ready, EjectPending or safe-ejecting disk is cold-removed; an
     * ejecting disk abandons its drain and the system SRB fails with it.
     * Starting/Configuring, already-removing and already-cold-removing disks
     * are busy.
     */
    status = ControlDiskColdRemove(disk, generation, FALSE);

    ControlSessionEndOp(Session);

    ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
}

VOID
ControlDiskFinalizeEject(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    PCONTROL_SESSION session;
    CONTROL_STOP_KIND stopKind;
    BOOLEAN claimed = FALSE;
    NTSTATUS status;
    KIRQL oldIrql;

    session = Disk->Session;
    if (session == NULL) {
        return;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    stopKind = Disk->StopKind;
    KeReleaseSpinLock(&session->Lock, oldIrql);

    /*
     * The adapter can also stop without any command from this driver: a PnP
     * remove/disable of the child adapter. The miniport then completes the
     * armed UnitWatch with an error; that is the only notification a bus
     * driver gets, so it is routed here as an external removal.
     */
    if (stopKind == ControlStopExternal) {
        ControlDiskFinalizeExternal(Disk, Generation);
        return;
    }

    status = ControlSessionBeginOp(session);
    if (!NT_SUCCESS(status)) {
        /* Closing or closed: the close path owns the disk now. */
        return;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if ((Disk->Generation == Generation) &&
        ((Disk->Phase == ControlDiskStopping) ||
         (Disk->Phase == ControlDiskEjectPending)) &&
        (Disk->StopKind == ControlStopEject) &&
        !Disk->WatchPending &&
        NT_SUCCESS(Disk->WatchStatus)) {
        Disk->Phase = ControlDiskRemoving;
        claimed = TRUE;
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);

    if (!claimed) {
        ControlSessionEndOp(session);
        return;
    }

    /*
     * The successful StopResponse moved the eject into cold-removal
     * semantics: SCSI already stopped the unit and swept its queues, so the
     * pipeline enters after that step. Before the ack nothing is cancelled
     * here; a failed or timed-out eject keeps the device.
     */
    (VOID)ControlDiskTeardown(session,
                              Disk,
                              Generation,
                              ControlTeardownEject,
                              FALSE);

    ControlSessionEndOp(session);
}

VOID
ControlDiskFinalizeExternal(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    PCONTROL_SESSION session;
    BOOLEAN claimed = FALSE;
    NTSTATUS status;
    KIRQL oldIrql;

    session = Disk->Session;
    if (session == NULL) {
        return;
    }

    status = ControlSessionBeginTeardownOp(session);
    if (!NT_SUCCESS(status)) {
        /* Closing or closed: the close path owns the disk now. */
        return;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if ((Disk->Generation == Generation) &&
        (Disk->Phase == ControlDiskRemoving) &&
        (Disk->StopKind == ControlStopExternal)) {
        claimed = TRUE;
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);

    if (!claimed) {
        ControlSessionEndOp(session);
        return;
    }

    /*
     * SCSI stopped the unit by itself (PnP removal / adapter stop), so the
     * pipeline enters after the unit-stop step. The adapter is still alive
     * when only the unit was removed: the pipeline detaches then, which
     * closes the SCSI event channel while the session slot and EventBuffer
     * are still alive. ChildGone means the adapter is gone; the endpoint is
     * already withdrawn and no Detach is sent.
     */
    (VOID)ControlDiskTeardown(session,
                              Disk,
                              Generation,
                              ControlTeardownExternal,
                              FALSE);

    ControlSessionEndOp(session);
}
