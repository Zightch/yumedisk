/*++
    bus/bus.c - dynamic child list, child PDO creation and the start
    observer.

    The child description carries the disk id and a generation, so a disk id
    that is released while its child is still being removed cannot collide
    with the next child that reuses the id. Child reporting only happens
    after EvtDevicePrepareHardware has enqueued the start work item; the
    CreateDisk transaction waits for that work item before it adds a
    description.

    A child start has no kernel PnP success notification. Success is the
    storport interface of that exact child appearing and answering the
    handshake; failure is the child PDO reporting DN_HAS_PROBLEM. The
    observer reads the devnode state on a delayed work item, never by
    timing out.
--*/

#include "../core/defs.h"
#include "../session/session.h"
#include "../transport/miniport.h"
#include "bus.h"
#include "disk.h"

#include <ntstrsafe.h>

/* DEVPKEY_Device_DevNodeStatus / DEVPKEY_Device_ProblemCode */
static const DEVPROPKEY CONTROL_DEVPKEY_DEVNODE_STATUS = {
    { 0x4340a6c5, 0x93fa, 0x4706,
      { 0x97, 0x2c, 0x7b, 0x64, 0x80, 0x08, 0xa5, 0xa7 } },
    2
};

static const DEVPROPKEY CONTROL_DEVPKEY_PROBLEM_CODE = {
    { 0x4340a6c5, 0x93fa, 0x4706,
      { 0x97, 0x2c, 0x7b, 0x64, 0x80, 0x08, 0xa5, 0xa7 } },
    3
};

#define CONTROL_DN_HAS_PROBLEM 0x00000400u
#define CONTROL_DN_STARTED     0x00000008u

static
PCONTROL_SESSION
ControlBusReferenceSession(
    _In_ PCONTROL_DEVICE Device)
{
    KIRQL oldIrql;
    PCONTROL_SESSION session;

    KeAcquireSpinLock(&Device->Lock, &oldIrql);
    session = Device->Session;
    if (session != NULL) {
        InterlockedIncrement(&session->PollRefs);
    }
    KeReleaseSpinLock(&Device->Lock, oldIrql);

    return session;
}

static
VOID
ControlBusDereferenceSession(
    _In_ PCONTROL_SESSION Session)
{
    if (InterlockedDecrement(&Session->PollRefs) == 0) {
        KeSetEvent(&Session->PollDoneEvent, IO_NO_INCREMENT, FALSE);
    }
}

/*
 * 磁盘行号（数组下标）与磁盘 id 是两件事：行按空位复用，id 由应用指定。
 * 调用方持有 Session->Lock。身份 = id + generation。
 */
static
PCONTROL_DISK
ControlBusFindDiskLocked(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskId,
    _In_ ULONG64 Generation)
{
    ULONG index;

    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        PCONTROL_DISK disk = &Session->Disks[index];

        if ((disk->Phase != ControlDiskFree) &&
            (disk->Id == DiskId) &&
            (disk->Generation == Generation)) {
            return disk;
        }
    }

    return NULL;
}

static
NTSTATUS
ControlBusReadDevNodeStatus(
    _In_ PDEVICE_OBJECT Pdo,
    _Out_ ULONG *DevNodeStatus,
    _Out_ ULONG *ProblemCode)
{
    ULONG value = 0;
    ULONG length = 0;
    DEVPROPTYPE type = 0;
    NTSTATUS status;

    *DevNodeStatus = 0;
    *ProblemCode = 0;

    status = IoGetDevicePropertyData(Pdo,
                                     &CONTROL_DEVPKEY_DEVNODE_STATUS,
                                     LOCALE_NEUTRAL,
                                     0,
                                     sizeof(value),
                                     &value,
                                     &length,
                                     &type);
    if (!NT_SUCCESS(status) || (length < sizeof(ULONG))) {
        return status;
    }
    *DevNodeStatus = value;

    value = 0;
    length = 0;
    type = 0;
    if (NT_SUCCESS(IoGetDevicePropertyData(Pdo,
                                           &CONTROL_DEVPKEY_PROBLEM_CODE,
                                           LOCALE_NEUTRAL,
                                           0,
                                           sizeof(value),
                                           &value,
                                           &length,
                                           &type)) &&
        (length >= sizeof(ULONG))) {
        *ProblemCode = value;
    }

    return STATUS_SUCCESS;
}

static
VOID
ControlBusSettleStart(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Status,
    _In_opt_ PDEVICE_OBJECT DeviceObject,
    _Out_ PBOOLEAN Applied)
{
    KIRQL oldIrql;
    BOOLEAN applied = FALSE;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if ((Disk->Generation == Generation) &&
        (Disk->Phase == ControlDiskStarting) &&
        !Disk->StartSettled) {
        Disk->StartSettled = TRUE;
        Disk->StartStatus = Status;
        if (NT_SUCCESS(Status)) {
            Disk->MiniportDeviceObject = DeviceObject;
        }
        applied = TRUE;
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (applied) {
        KeSetEvent(&Disk->StartEvent, IO_NO_INCREMENT, FALSE);
    } else {
        if (DeviceObject != NULL) {
            ObDereferenceObject(DeviceObject);
        }
    }

    *Applied = applied;
}

static
VOID
ControlBusObserveDisk(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk)
{
    KIRQL oldIrql;
    BOOLEAN pending;
    ULONG64 generation;
    WDFDEVICE child;
    PDEVICE_OBJECT pdo = NULL;
    ULONG devNodeStatus = 0;
    ULONG problemCode = 0;
    PDEVICE_OBJECT deviceObject = NULL;
    BOOLEAN applied = FALSE;
    NTSTATUS status;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    pending = (Disk->Phase == ControlDiskStarting) && !Disk->StartSettled;
    generation = Disk->Generation;
    child = Disk->ChildDevice;
    if (pending && (Disk->ChildPdo != NULL)) {
        /*
         * The child cleanup clears ChildPdo under this lock, so a reference
         * taken here is always taken while the PDO is still alive. The
         * reference covers the property query and the interface walk below.
         */
        pdo = Disk->ChildPdo;
        ObReferenceObject(pdo);
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (!pending || (pdo == NULL) || (child == NULL)) {
        return;
    }

    /*
     * Success is the storport interface of this exact child answering the
     * handshake; the devnode status only supplies the failure state below.
     */
    status = ControlMiniportOpenForPdo(pdo, &deviceObject);
    if (NT_SUCCESS(status)) {
        ControlBusSettleStart(Session,
                              Disk,
                              generation,
                              STATUS_SUCCESS,
                              deviceObject,
                              &applied);
        ObDereferenceObject(pdo);
        return;
    }

    if (status == STATUS_REVISION_MISMATCH) {
        ControlBusSettleStart(Session,
                              Disk,
                              generation,
                              status,
                              NULL,
                              &applied);
        ObDereferenceObject(pdo);
        return;
    }

    status = ControlBusReadDevNodeStatus(pdo, &devNodeStatus, &problemCode);
    if (NT_SUCCESS(status) &&
        ((devNodeStatus & CONTROL_DN_HAS_PROBLEM) != 0)) {
        UNREFERENCED_PARAMETER(problemCode);
        ControlBusSettleStart(Session,
                              Disk,
                              generation,
                              STATUS_DEVICE_NOT_READY,
                              NULL,
                              &applied);
    }

    /* Still starting: the interface is not there and no problem was
       reported. The timer looks again. */
    ObDereferenceObject(pdo);
}

static
VOID
ControlBusObserveStarting(
    _In_ PCONTROL_DEVICE Device)
{
    PCONTROL_SESSION session;
    ULONG index;
    BOOLEAN stillStarting = FALSE;

    session = ControlBusReferenceSession(Device);
    if (session == NULL) {
        return;
    }

    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        KIRQL oldIrql;
        BOOLEAN pending;

        KeAcquireSpinLock(&session->Lock, &oldIrql);
        pending = (session->Disks[index].Phase == ControlDiskStarting) &&
                  !session->Disks[index].StartSettled;
        KeReleaseSpinLock(&session->Lock, oldIrql);

        if (!pending) {
            continue;
        }

        ControlBusObserveDisk(session, &session->Disks[index]);
        stillStarting = TRUE;
    }

    if (stillStarting && !Device->Shutdown) {
        WdfTimerStart(Device->StartTimer,
                      WDF_REL_TIMEOUT_IN_MS(CONTROL_START_POLL_MS));
    }

    ControlBusDereferenceSession(session);
}

static
VOID
ControlEvtStartTimer(
    _In_ WDFTIMER Timer)
{
    WDFDEVICE device;
    PCONTROL_DEVICE context;

    device = WdfTimerGetParentObject(Timer);
    context = ControlGetDeviceContext(device);
    WdfWorkItemEnqueue(context->StartWorkItem);
}

static
VOID
ControlEvtStartWorkItem(
    _In_ WDFWORKITEM WorkItem)
{
    WDFDEVICE device;
    PCONTROL_DEVICE context;

    device = WdfWorkItemGetParentObject(WorkItem);
    context = ControlGetDeviceContext(device);

    if (!context->BusStarted) {
        context->BusStarted = TRUE;
        KeSetEvent(&context->BusStartedEvent, IO_NO_INCREMENT, FALSE);
    }

    ControlBusObserveStarting(context);
}

VOID
ControlBusStartWorkItem(
    _In_ PCONTROL_DEVICE Device)
{
    WdfWorkItemEnqueue(Device->StartWorkItem);
}

VOID
ControlBusWaitStarted(
    _In_ PCONTROL_DEVICE Device)
{
    while (!Device->BusStarted) {
        KeWaitForSingleObject(&Device->BusStartedEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }
}

VOID
ControlBusArmStartWatch(
    _In_ PCONTROL_DEVICE Device)
{
    if ((Device->StartTimer != NULL) && !Device->Shutdown) {
        WdfTimerStart(Device->StartTimer,
                      WDF_REL_TIMEOUT_IN_MS(CONTROL_START_POLL_MS));
    }
}

NTSTATUS
ControlBusInitialize(
    _In_ PCONTROL_DEVICE Device)
{
    WDF_CHILD_LIST_CONFIG listConfig;
    WDF_TIMER_CONFIG timerConfig;
    WDF_WORKITEM_CONFIG workItemConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    NTSTATUS status;

    WDF_CHILD_LIST_CONFIG_INIT(&listConfig,
                               sizeof(CONTROL_CHILD_ID),
                               ControlEvtChildListCreateDevice);

    status = WdfChildListCreate(Device->Device,
                                &listConfig,
                                WDF_NO_OBJECT_ATTRIBUTES,
                                &Device->ChildList);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_TIMER_CONFIG_INIT(&timerConfig, ControlEvtStartTimer);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device->Device;
    status = WdfTimerCreate(&timerConfig, &attributes, &Device->StartTimer);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_WORKITEM_CONFIG_INIT(&workItemConfig, ControlEvtStartWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device->Device;
    status = WdfWorkItemCreate(&workItemConfig,
                               &attributes,
                               &Device->StartWorkItem);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return STATUS_SUCCESS;
}

VOID
ControlBusTeardown(
    _In_ PCONTROL_DEVICE Device)
{
    /* Stop the timer first: a callback that fires after the flush would
       enqueue the work item again. */
    if (Device->StartTimer != NULL) {
        WdfTimerStop(Device->StartTimer, TRUE);
    }
    if (Device->StartWorkItem != NULL) {
        WdfWorkItemFlush(Device->StartWorkItem);
    }
}

NTSTATUS
ControlBusReportChild(
    _In_ PCONTROL_DEVICE Device,
    _In_ PCONTROL_DISK Disk)
{
    CONTROL_CHILD_ID description;
    NTSTATUS status;

    RtlZeroMemory(&description, sizeof(description));
    WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER_INIT(&description.Header,
                                                     sizeof(description));
    description.DiskId = Disk->Id;
    description.Reserved = 0;
    description.Generation = Disk->Generation;

    status = WdfChildListAddOrUpdateChildDescriptionAsPresent(
        Device->ChildList,
        &description.Header,
        NULL);
    if (NT_SUCCESS(status)) {
        Disk->ChildReported = TRUE;
    }

    return status;
}

VOID
ControlBusRemoveChild(
    _In_ PCONTROL_DEVICE Device,
    _In_ PCONTROL_DISK Disk)
{
    CONTROL_CHILD_ID description;

    if (!Disk->ChildReported || Disk->ChildMissing) {
        return;
    }

    RtlZeroMemory(&description, sizeof(description));
    WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER_INIT(&description.Header,
                                                     sizeof(description));
    description.DiskId = Disk->Id;
    description.Reserved = 0;
    description.Generation = Disk->Generation;

    (VOID)WdfChildListUpdateChildDescriptionAsMissing(Device->ChildList,
                                                      &description.Header);
    Disk->ChildMissing = TRUE;
}

VOID
ControlBusRemoveAllChildren(
    _In_ PCONTROL_DEVICE Device)
{
    PCONTROL_SESSION session;
    ULONG index;

    session = ControlBusReferenceSession(Device);
    if (session == NULL) {
        return;
    }

    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        KIRQL oldIrql;
        BOOLEAN reported;

        KeAcquireSpinLock(&session->Lock, &oldIrql);
        reported = (session->Disks[index].Phase != ControlDiskFree) &&
                   session->Disks[index].ChildReported;
        KeReleaseSpinLock(&session->Lock, oldIrql);

        if (reported) {
            ControlBusRemoveChild(Device, &session->Disks[index]);
        }
    }

    ControlBusDereferenceSession(session);
}

NTSTATUS
ControlEvtChildListCreateDevice(
    _In_ WDFCHILDLIST ChildList,
    _In_ PWDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER IdentificationDescription,
    _In_ PWDFDEVICE_INIT ChildInit)
{
    PCONTROL_CHILD_ID description;
    PCONTROL_DEVICE device;
    PCONTROL_SESSION session;
    PCONTROL_CHILD childContext;
    WDFDEVICE child = NULL;
    WDF_OBJECT_ATTRIBUTES attributes;
    UNICODE_STRING hardwareId;
    UNICODE_STRING instanceId;
    WCHAR instanceBuffer[40];
    NTSTATUS status;
    KIRQL oldIrql;

    description = CONTAINING_RECORD(IdentificationDescription,
                                    CONTROL_CHILD_ID,
                                    Header);
    device = ControlGetDeviceContext(WdfChildListGetDevice(ChildList));

    RtlInitUnicodeString(&hardwareId, CONTROL_CHILD_HARDWARE_ID);

    status = RtlStringCbPrintfW(instanceBuffer,
                                sizeof(instanceBuffer),
                                L"%08x-%016I64x",
                                description->DiskId,
                                description->Generation);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    RtlInitUnicodeString(&instanceId, instanceBuffer);

    /* The device id is what makes PnP build a devnode for the child; the
       hardware id is the INF match key. */
    status = WdfPdoInitAssignDeviceID(ChildInit, &hardwareId);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfPdoInitAddHardwareID(ChildInit, &hardwareId);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfPdoInitAssignInstanceID(ChildInit, &instanceId);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CONTROL_CHILD);
    attributes.EvtCleanupCallback = ControlBusChildCleanup;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;

    status = WdfDeviceCreate(&ChildInit, &attributes, &child);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    childContext = ControlGetChildContext(child);
    childContext->Device = device;
    childContext->Child = child;
    childContext->DiskId = description->DiskId;
    childContext->Generation = description->Generation;

    InterlockedIncrement(&device->ChildrenAlive);

    /* Attach the PDO to the disk node the description names. */
    session = ControlBusReferenceSession(device);
    if (session != NULL) {
        PCONTROL_DISK disk;

        KeAcquireSpinLock(&session->Lock, &oldIrql);
        disk = ControlBusFindDiskLocked(session,
                                        description->DiskId,
                                        description->Generation);
        if ((disk != NULL) && (disk->Phase == ControlDiskStarting)) {
            disk->ChildDevice = child;
            disk->ChildPdo = WdfDeviceWdmGetPhysicalDevice(child);
        }
        KeReleaseSpinLock(&session->Lock, oldIrql);
        ControlBusDereferenceSession(session);
    }

    return STATUS_SUCCESS;
}

VOID
ControlBusChildCleanup(
    _In_ WDFOBJECT Object)
{
    PCONTROL_CHILD childContext;
    PCONTROL_DEVICE device;
    PCONTROL_SESSION session;
    PCONTROL_DISK disk = NULL;
    PDEVICE_OBJECT deviceObject = NULL;
    BOOLEAN matched = FALSE;
    BOOLEAN external = FALSE;
    KIRQL oldIrql;

    childContext = ControlGetChildContext(Object);
    device = childContext->Device;
    if (device == NULL) {
        return;
    }

    session = ControlBusReferenceSession(device);
    if (session != NULL) {
        KeAcquireSpinLock(&session->Lock, &oldIrql);
        disk = ControlBusFindDiskLocked(session,
                                        childContext->DiskId,
                                        childContext->Generation);
        if ((disk != NULL) &&
            (disk->ChildDevice == childContext->Child) &&
            (disk->Phase != ControlDiskFree)) {
            matched = TRUE;
            disk->ChildGone = TRUE;

            if (disk->Phase == ControlDiskStarting) {
                if (!disk->StartSettled) {
                    disk->StartSettled = TRUE;
                    disk->StartStatus = STATUS_DEVICE_NOT_READY;
                }
            } else if (disk->Phase == ControlDiskReady) {
                external = TRUE;
                disk->Phase = ControlDiskRemoving;
                disk->StopKind = ControlStopCold;
                disk->Broken = TRUE;
            }

            deviceObject = disk->MiniportDeviceObject;
            disk->MiniportDeviceObject = NULL;
            disk->ChildPdo = NULL;
            disk->SubmitRoutine = 0;
            disk->MiniportContext = 0;
            disk->EndpointAttached = FALSE;
            disk->EventArmed = FALSE;
        }
        KeReleaseSpinLock(&session->Lock, oldIrql);

        if (matched) {
            /*
             * No submission or synchronous command may still be inside the
             * adapter when its device object reference is dropped. The cleanup
             * callback may run at DISPATCH, so only wait where that is legal;
             * a removal transaction has already waited before it marked the
             * child missing, which is the normal path.
             */
            if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
                ControlDiskWaitSubmits(disk);
                ControlDiskWaitSync(disk);
            }
            KeSetEvent(&disk->StartEvent, IO_NO_INCREMENT, FALSE);
            KeSetEvent(&disk->ChildGoneEvent, IO_NO_INCREMENT, FALSE);

            if (external) {
                /*
                 * An external disable/remove is a removal the application
                 * did not ask for: generate TargetRemoved, drop the child
                 * description so the device does not come back on the next
                 * enumeration, then release the row.
                 */
                ControlDiskEmitTargetRemoved(disk);
                ControlBusRemoveChild(device, disk);

                KeAcquireSpinLock(&session->Lock, &oldIrql);
                if ((disk->ChildDevice == childContext->Child) &&
                    (disk->Generation == childContext->Generation)) {
                    disk->Phase = ControlDiskFree;
                    disk->Generation = 0;
                    disk->ChildDevice = NULL;
                    disk->ChildPdo = NULL;
                    disk->ChildReported = FALSE;
                    disk->ChildMissing = FALSE;
                }
                KeReleaseSpinLock(&session->Lock, oldIrql);
            }
        }

        ControlBusDereferenceSession(session);
    }

    if (deviceObject != NULL) {
        ObDereferenceObject(deviceObject);
    }

    if (InterlockedDecrement(&device->ChildrenAlive) == 0) {
        KeSetEvent(&device->ChildrenEvent, IO_NO_INCREMENT, FALSE);
    }
}
