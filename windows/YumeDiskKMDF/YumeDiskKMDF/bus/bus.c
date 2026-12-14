/*++
    bus/bus.c - dynamic child list, child PDO creation and the start
    observer.

    The child description carries the disk id and a generation, so a disk id
    that is released while its child is still being removed cannot collide
    with the next child that reuses the id. Child reporting only happens
    after EvtDevicePrepareHardware has enqueued the start work item; the
    CreateDisk transaction waits for that work item before it adds a
    description.

    A child start has no kernel PnP success notification, so the child
    reports its own result: at the end of HwInitialize the miniport sends
    IOCTL_YUMEDISK_ADAPTER_STATE to the bus device interface, and the bus
    settles the CreateDisk transaction from that report alone. The same report
    carries the control endpoint (SubmitRoutine/MiniportContext) and the
    component version. If no report arrives, the transaction waits: driver
    image/load/signature/reboot problems are outside this driver's boundary and
    are not observed here.
--*/

#include <initguid.h>
#include "../core/defs.h"
#include "../session/session.h"
#include "../transport/miniport.h"
#include "bus.h"
#include "disk.h"

#include <ntstrsafe.h>
#include <ntddstor.h>
#include <devpkey.h>
#include <wdmguid.h>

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

/* ------------------------------------------------------------------ */
/* 磁盘对象的友好名称                                                  */
/* ------------------------------------------------------------------ */

/*
 * CreateDisk.FriendlyName 由应用给出，KMDF 在系统磁盘对象出现时写到它的
 * DEVPKEY_Device_FriendlyName 上。alpha6.2 用磁盘实例 ID 里的 target 字段找
 * 应用盘标识；新版每盘一个 adapter、单元固定 0/0/0，实例 ID 不再区分盘。
 * 这里改用磁盘 PDO 的父实例：它就是我们给子适配器分配的
 * "YUMEDISK\SCSIADAPTER\<bus>&%08x-%016I64x"，末尾的 id + generation 直接
 * 对应盘行。名称应用是异步尽力而为，不参与建盘事务，也不在启动窗口里等待。
 */

static
BOOLEAN
ControlBusHexDigit(
    _In_ WCHAR Character,
    _Out_ PUCHAR Value)
{
    if ((Character >= L'0') && (Character <= L'9')) {
        *Value = (UCHAR)(Character - L'0');
        return TRUE;
    }
    if ((Character >= L'A') && (Character <= L'F')) {
        *Value = (UCHAR)(Character - L'A' + 10);
        return TRUE;
    }
    if ((Character >= L'a') && (Character <= L'f')) {
        *Value = (UCHAR)(Character - L'a' + 10);
        return TRUE;
    }
    return FALSE;
}

static
BOOLEAN
ControlBusParseChildIdentity(
    _In_reads_(Chars) const WCHAR *Text,
    _In_ ULONG Chars,
    _Out_ PULONG DiskId,
    _Out_ PULONG64 Generation)
{
    static const WCHAR prefix[] = L"YUMEDISK\\SCSIADAPTER\\";
    const ULONG prefixChars = RTL_NUMBER_OF(prefix) - 1u;
    ULONG start = 0;
    ULONG index;
    ULONG id = 0;
    ULONG64 generation = 0;
    UCHAR digit;

    /* 末段固定是 "%08x-%016I64x"：8 + 1 + 16 个字符。 */
    if (Chars <= prefixChars + 25u) {
        return FALSE;
    }
    for (index = 0; index < prefixChars; index++) {
        if (RtlUpcaseUnicodeChar(Text[index]) != prefix[index]) {
            return FALSE;
        }
    }
    for (index = Chars; index > prefixChars; index--) {
        if (Text[index - 1u] == L'&') {
            start = index;
            break;
        }
    }
    if ((start == 0) || ((Chars - start) != 25u)) {
        return FALSE;
    }
    for (index = 0; index < 8u; index++) {
        if (!ControlBusHexDigit(Text[start + index], &digit)) {
            return FALSE;
        }
        id = (id << 4) | digit;
    }
    if (Text[start + 8u] != L'-') {
        return FALSE;
    }
    for (index = 0; index < 16u; index++) {
        if (!ControlBusHexDigit(Text[start + 9u + index], &digit)) {
            return FALSE;
        }
        generation = (generation << 4) | digit;
    }

    *DiskId = id;
    *Generation = generation;
    return TRUE;
}

static
VOID
ControlBusApplyFriendlyName(
    _In_ PCONTROL_DEVICE Device,
    _In_ PUNICODE_STRING Link)
{
    PFILE_OBJECT fileObject = NULL;
    PDEVICE_OBJECT interfaceDevice = NULL;
    PDEVICE_OBJECT pdo = NULL;
    PCONTROL_SESSION session;
    PCONTROL_DISK disk = NULL;
    WCHAR parent[256];
    WCHAR name[YUMEDISK_FRIENDLY_NAME_MAX_CHARS];
    ULONG required = 0;
    ULONG chars;
    ULONG length;
    ULONG id = 0;
    ULONG64 generation = 0;
    DEVPROPTYPE type = 0;
    BOOLEAN found = FALSE;
    KIRQL oldIrql;
    NTSTATUS status;

    if ((Link == NULL) || (Link->Buffer == NULL)) {
        return;
    }

    status = IoGetDeviceObjectPointer(Link,
                                      FILE_READ_ATTRIBUTES,
                                      &fileObject,
                                      &interfaceDevice);
    if (!NT_SUCCESS(status) || (fileObject == NULL)) {
        return;
    }
    pdo = IoGetDeviceAttachmentBaseRef(interfaceDevice);
    ObDereferenceObject(fileObject);
    if (pdo == NULL) {
        return;
    }

    RtlZeroMemory(parent, sizeof(parent));
    status = IoGetDevicePropertyData(pdo,
                                     &DEVPKEY_Device_Parent,
                                     LOCALE_NEUTRAL,
                                     0,
                                     sizeof(parent) - sizeof(WCHAR),
                                     parent,
                                     &required,
                                     &type);
    if (!NT_SUCCESS(status) ||
        (type != DEVPROP_TYPE_STRING) ||
        (required < sizeof(WCHAR))) {
        ObDereferenceObject(pdo);
        return;
    }
    parent[RTL_NUMBER_OF(parent) - 1u] = L'\0';
    chars = required / sizeof(WCHAR);
    if (chars > RTL_NUMBER_OF(parent)) {
        chars = RTL_NUMBER_OF(parent);
    }
    length = 0;
    while ((length < chars) && (parent[length] != L'\0')) {
        length++;
    }
    if (!ControlBusParseChildIdentity(parent, length, &id, &generation)) {
        ObDereferenceObject(pdo);
        return;
    }

    session = ControlBusReferenceSession(Device);
    if (session != NULL) {
        KeAcquireSpinLock(&session->Lock, &oldIrql);
        disk = ControlBusFindDiskLocked(session, id, generation);
        if ((disk != NULL) && disk->NamePending) {
            RtlCopyMemory(name, disk->FriendlyName, sizeof(name));
            name[RTL_NUMBER_OF(name) - 1u] = L'\0';
            found = TRUE;
        }
        KeReleaseSpinLock(&session->Lock, oldIrql);
        ControlBusDereferenceSession(session);
    }

    if (found) {
        length = 0;
        while ((length < RTL_NUMBER_OF(name)) && (name[length] != L'\0')) {
            length++;
        }
        if (length != 0) {
            /* FDO 会让 PnP 判非法 PDO（0xCA）；必须写 PDO。 */
            (VOID)IoSetDevicePropertyData(
                pdo,
                &DEVPKEY_Device_FriendlyName,
                LOCALE_NEUTRAL,
                0,
                DEVPROP_TYPE_STRING,
                (length + 1u) * (ULONG)sizeof(WCHAR),
                name);
        }
    }

    ObDereferenceObject(pdo);
}

static
NTSTATUS
ControlBusDiskInterfaceNotification(
    _In_ PVOID NotificationStructure,
    _In_opt_ PVOID Context)
{
    PDEVICE_INTERFACE_CHANGE_NOTIFICATION notification;

    notification = (PDEVICE_INTERFACE_CHANGE_NOTIFICATION)NotificationStructure;
    if ((Context == NULL) || (notification == NULL) ||
        (notification->SymbolicLinkName == NULL) ||
        (notification->Size < sizeof(DEVICE_INTERFACE_CHANGE_NOTIFICATION)) ||
        !RtlEqualMemory(&notification->Event,
                        &GUID_DEVICE_INTERFACE_ARRIVAL,
                        sizeof(GUID)) ||
        !RtlEqualMemory(&notification->InterfaceClassGuid,
                        &GUID_DEVINTERFACE_DISK,
                        sizeof(GUID))) {
        return STATUS_SUCCESS;
    }

    ControlBusApplyFriendlyName((PCONTROL_DEVICE)Context,
                                notification->SymbolicLinkName);
    return STATUS_SUCCESS;
}

NTSTATUS
ControlBusRegisterDiskNotifications(
    _In_ PCONTROL_DEVICE Device)
{
    PDRIVER_OBJECT driverObject;

    driverObject = WdfDriverWdmGetDriverObject(WdfDeviceGetDriver(Device->Device));
    return IoRegisterPlugPlayNotification(
        EventCategoryDeviceInterfaceChange,
        PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
        (PVOID)&GUID_DEVINTERFACE_DISK,
        driverObject,
        ControlBusDiskInterfaceNotification,
        Device,
        &Device->DiskNotification);
}

VOID
ControlBusUnregisterDiskNotifications(
    _In_ PCONTROL_DEVICE Device)
{
    if (Device->DiskNotification != NULL) {
        (VOID)IoUnregisterPlugPlayNotificationEx(Device->DiskNotification);
        Device->DiskNotification = NULL;
    }
}

static
VOID
ControlBusSettleStart(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Status,
    _In_opt_ PDEVICE_OBJECT DeviceObject,
    _In_ ULONG64 EndpointSubmitRoutine,
    _In_ ULONG64 EndpointContext,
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
            Disk->SubmitRoutine = EndpointSubmitRoutine;
            Disk->MiniportContext = EndpointContext;
            Disk->EndpointAttached = TRUE;
            /* The first report means the child adapter is up and the unit is
               Creating; the create transaction configures it next. */
            Disk->Phase = ControlDiskConfiguring;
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

/*
 * 子适配器启动结果上报。miniport 在 HwInitialize 结束时同步发一次：成功带
 * storport FDO，失败带 NTSTATUS。总线只做匹配与 settle，绝不回打适配器——
 * 上报线程正卡在这次 IOCTL 上，回打会和它自己的启动串行化。
 */
static
PCONTROL_DISK
ControlBusFindStartingByPdoLocked(
    _In_ PCONTROL_SESSION Session,
    _In_ PDEVICE_OBJECT Pdo)
{
    ULONG index;

    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        PCONTROL_DISK disk = &Session->Disks[index];

        if ((disk->Phase == ControlDiskStarting) &&
            !disk->StartSettled &&
            (disk->ChildPdo == Pdo)) {
            return disk;
        }
    }

    return NULL;
}

VOID
ControlBusHandleAdapterState(
    _In_ PCONTROL_DEVICE context,
    _In_ WDFREQUEST Request)
{
    PCONTROL_SESSION session;
    PCONTROL_DISK disk = NULL;
    PYUMEDISK_ADAPTER_STATE state;
    PVOID buffer = NULL;
    PDEVICE_OBJECT fdo;
    PDEVICE_OBJECT base;
    PDEVICE_OBJECT referenced = NULL;
    PDEVICE_OBJECT pdo;
    ULONG64 generation = 0;
    NTSTATUS settleStatus;
    NTSTATUS status;
    BOOLEAN applied = FALSE;
    KIRQL oldIrql;

    if (WdfRequestGetRequestorMode(Request) != KernelMode) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    status = WdfRequestRetrieveInputBuffer(Request,
                                           sizeof(YUMEDISK_ADAPTER_STATE),
                                           &buffer,
                                           NULL);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    state = (PYUMEDISK_ADAPTER_STATE)buffer;
    if ((state->Size != sizeof(YUMEDISK_ADAPTER_STATE)) ||
        ((state->Flags & ~YUMEDISK_ADAPTER_STATE_FLAG_READY) != 0) ||
        (state->AdapterFdo == 0) ||
        (state->PhysicalPdo == 0)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    fdo = (PDEVICE_OBJECT)(ULONG_PTR)state->AdapterFdo;
    pdo = (PDEVICE_OBJECT)(ULONG_PTR)state->PhysicalPdo;
    base = IoGetDeviceAttachmentBaseRef(fdo);
    if ((base == NULL) || (base != pdo)) {
        if (base != NULL) {
            ObDereferenceObject(base);
        }
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    ObDereferenceObject(base);

    if ((state->Flags & YUMEDISK_ADAPTER_STATE_FLAG_READY) != 0) {
        if ((state->VersionBe != YUMEDISK_COMPONENT_VERSION_BE) ||
            (state->UnitState != (ULONG)YumeDiskUnitCreating) ||
            (state->Endpoint.Version != YUMEDISK_CONTROL_ENDPOINT_VERSION) ||
            (state->Endpoint.Size !=
             (ULONG)sizeof(YUMEDISK_CONTROL_ENDPOINT)) ||
            (state->Endpoint.SubmitRoutine == 0) ||
            (state->Endpoint.MiniportContext == 0)) {
            /* 版本与端点形状都在这一条上报里校验；失败按版本不匹配结算，
               不持有 FDO 引用。 */
            settleStatus = STATUS_REVISION_MISMATCH;
        } else {
            settleStatus = STATUS_SUCCESS;
            ObReferenceObject(fdo);
            referenced = fdo;
        }
    } else {
        settleStatus = (NTSTATUS)state->Status;
        if (NT_SUCCESS(settleStatus)) {
            settleStatus = STATUS_DEVICE_NOT_READY;
        }
    }

    session = ControlBusReferenceSession(context);
    if (session != NULL) {
        KeAcquireSpinLock(&session->Lock, &oldIrql);
        disk = ControlBusFindStartingByPdoLocked(session, pdo);
        if (disk != NULL) {
            generation = disk->Generation;
        }
        KeReleaseSpinLock(&session->Lock, oldIrql);

        if (disk != NULL) {
            ControlBusSettleStart(session,
                                  disk,
                                  generation,
                                  settleStatus,
                                  referenced,
                                  state->Endpoint.SubmitRoutine,
                                  state->Endpoint.MiniportContext,
                                  &applied);
            /* settle 接管了那个引用（成功存盘行，失败释放）。 */
            referenced = NULL;
            UNREFERENCED_PARAMETER(applied);
        }

        ControlBusDereferenceSession(session);
    }

    if (referenced != NULL) {
        ObDereferenceObject(referenced);
    }

    /* 没有本总线的盘行：让 miniport 去试下一个总线接口。 */
    WdfRequestComplete(Request,
                       (disk != NULL) ? STATUS_SUCCESS : STATUS_NOT_FOUND);
}

static
PCONTROL_DISK
ControlBusFindConfiguringByPdoLocked(
    _In_ PCONTROL_SESSION Session,
    _In_ PDEVICE_OBJECT Pdo)
{
    ULONG index;

    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        PCONTROL_DISK disk = &Session->Disks[index];

        if ((disk->Phase == ControlDiskConfiguring) &&
            (disk->ChildPdo == Pdo)) {
            return disk;
        }
    }

    return NULL;
}

/*
 * SCSI PrepareReady：ConfigureUnit 之后由子适配器的常驻 worker 发出。盘行还在
 * Configuring 时挂起请求，等建盘线程发布盘行后以成功/失败/取消完成；其他阶段
 * 立即给出确定结果，SCSI 据此 Terminated。SCSI 不补发失败通知，一次发送失败
 * 就直接终止单元。
 */
VOID
ControlBusHandlePrepareReady(
    _In_ PCONTROL_DEVICE Device,
    _In_ WDFREQUEST Request)
{
    PYUMEDISK_PREPARE_READY prepare;
    PVOID buffer = NULL;
    PDEVICE_OBJECT fdo;
    PDEVICE_OBJECT base;
    PDEVICE_OBJECT pdo;
    PCONTROL_SESSION session;
    PCONTROL_DISK disk = NULL;
    ULONG64 generation = 0;
    NTSTATUS status;
    KIRQL oldIrql;

    if (WdfRequestGetRequestorMode(Request) != KernelMode) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    status = WdfRequestRetrieveInputBuffer(Request,
                                           sizeof(YUMEDISK_PREPARE_READY),
                                           &buffer,
                                           NULL);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    prepare = (PYUMEDISK_PREPARE_READY)buffer;
    if ((prepare->Size != sizeof(YUMEDISK_PREPARE_READY)) ||
        (prepare->Flags != 0) ||
        (prepare->AdapterFdo == 0) ||
        (prepare->PhysicalPdo == 0)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    fdo = (PDEVICE_OBJECT)(ULONG_PTR)prepare->AdapterFdo;
    pdo = (PDEVICE_OBJECT)(ULONG_PTR)prepare->PhysicalPdo;
    base = IoGetDeviceAttachmentBaseRef(fdo);
    if ((base == NULL) || (base != pdo)) {
        if (base != NULL) {
            ObDereferenceObject(base);
        }
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    ObDereferenceObject(base);

    session = ControlBusReferenceSession(Device);
    if (session == NULL) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    disk = ControlBusFindConfiguringByPdoLocked(session, pdo);
    if (disk != NULL) {
        generation = disk->Generation;
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);

    if (disk == NULL) {
        WdfRequestComplete(Request, STATUS_NOT_FOUND);
    } else {
        ControlDiskPrepareArrive(session, disk, generation, Request);
    }

    ControlBusDereferenceSession(session);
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

    /*
     * 只做总线启动闸门：子设备必须在总线启动之后报告，否则 PnP 不枚举。
     * 子适配器起来没有就绪，由它自己向总线反向上报，这里不观察、不轮询。
     */
    if (!context->BusStarted) {
        context->BusStarted = TRUE;
        KeSetEvent(&context->BusStartedEvent, IO_NO_INCREMENT, FALSE);
    }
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

NTSTATUS
ControlBusInitialize(
    _In_ PCONTROL_DEVICE Device)
{
    WDF_CHILD_LIST_CONFIG listConfig;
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

    WDF_WORKITEM_CONFIG_INIT(&workItemConfig, ControlEvtStartWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device->Device;
    status = WdfWorkItemCreate(&workItemConfig,
                               &attributes,
                               &Device->StartWorkItem);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* 磁盘接口通知由 EvtDevicePrepareHardware 注册，ReleaseHardware 注销：
       Prepare 从未执行的设备不会留下指向已释放 CONTEXT_DEVICE 的回调。 */
    return STATUS_SUCCESS;
}

VOID
ControlBusTeardown(
    _In_ PCONTROL_DEVICE Device)
{
    /* PASSIVE（EvtDeviceReleaseHardware）：先撤磁盘接口通知，再收 work item。 */
    ControlBusUnregisterDiskNotifications(Device);
    if (Device->StartWorkItem != NULL) {
        WdfWorkItemFlush(Device->StartWorkItem);
    }
}

NTSTATUS
ControlBusReportChild(
    _In_ PCONTROL_DEVICE Device,
    _In_ PCONTROL_DISK Disk)
{
    PCONTROL_SESSION session;
    CONTROL_CHILD_ID description;
    ULONG id;
    ULONG64 generation;
    KIRQL oldIrql;
    NTSTATUS status;

    session = Disk->Session;
    if (session == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    /* 身份在会话锁内快照；ChildReported 也只在同一把锁内写，迟到的
       上报不会落到复用了同一行号的下一代盘行上。 */
    KeAcquireSpinLock(&session->Lock, &oldIrql);
    id = Disk->Id;
    generation = Disk->Generation;
    KeReleaseSpinLock(&session->Lock, oldIrql);

    RtlZeroMemory(&description, sizeof(description));
    WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER_INIT(&description.Header,
                                                     sizeof(description));
    description.DiskId = id;
    description.Reserved = 0;
    description.Generation = generation;

    status = WdfChildListAddOrUpdateChildDescriptionAsPresent(
        Device->ChildList,
        &description.Header,
        NULL);

    if (NT_SUCCESS(status)) {
        KeAcquireSpinLock(&session->Lock, &oldIrql);
        if ((Disk->Generation == generation) &&
            (Disk->Phase != ControlDiskFree)) {
            Disk->ChildReported = TRUE;
        }
        KeReleaseSpinLock(&session->Lock, oldIrql);
    }

    return status;
}

/*
 * 按 id + generation 标记子设备缺失。识别描述自带这两项，所以即使盘行在
 * 调用期间被释放并复用，动作也只作用在原来那一代子设备上；ChildMissing
 * 只在盘行仍属于同一代时写回。WDF 子设备列表调用不在会话锁内执行。
 */
static
VOID
ControlBusMarkChildMissing(
    _In_ PCONTROL_DEVICE Device,
    _In_ ULONG DiskId,
    _In_ ULONG64 Generation)
{
    CONTROL_CHILD_ID description;
    PCONTROL_SESSION session;
    PCONTROL_DISK disk;
    KIRQL oldIrql;

    RtlZeroMemory(&description, sizeof(description));
    WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER_INIT(&description.Header,
                                                     sizeof(description));
    description.DiskId = DiskId;
    description.Reserved = 0;
    description.Generation = Generation;

    (VOID)WdfChildListUpdateChildDescriptionAsMissing(Device->ChildList,
                                                      &description.Header);

    session = ControlBusReferenceSession(Device);
    if (session == NULL) {
        return;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    disk = ControlBusFindDiskLocked(session, DiskId, Generation);
    if (disk != NULL) {
        disk->ChildMissing = TRUE;
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);

    ControlBusDereferenceSession(session);
}

VOID
ControlBusRemoveChild(
    _In_ PCONTROL_DEVICE Device,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    PCONTROL_SESSION session = Disk->Session;
    ULONG id = 0;
    BOOLEAN remove = FALSE;
    KIRQL oldIrql;

    if (session == NULL) {
        return;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if ((Disk->Generation == Generation) &&
        (Disk->Phase != ControlDiskFree) &&
        Disk->ChildReported &&
        !Disk->ChildMissing) {
        id = Disk->Id;
        remove = TRUE;
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);

    if (remove) {
        ControlBusMarkChildMissing(Device, id, Generation);
    }
}

VOID
ControlBusRemoveAllChildren(
    _In_ PCONTROL_DEVICE Device)
{
    typedef struct _CONTROL_CHILD_KEY {
        ULONG DiskId;
        ULONG64 Generation;
    } CONTROL_CHILD_KEY;

    CONTROL_CHILD_KEY keys[CONTROL_MAX_DISKS];
    PCONTROL_SESSION session;
    ULONG count = 0;
    ULONG index;
    KIRQL oldIrql;

    session = ControlBusReferenceSession(Device);
    if (session == NULL) {
        return;
    }

    /* 快照只带 id + generation：之后的动作按身份校验，不会作用到快照之后
       被释放并复用了同一行号的盘行。 */
    KeAcquireSpinLock(&session->Lock, &oldIrql);
    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        PCONTROL_DISK disk = &session->Disks[index];

        if ((disk->Phase != ControlDiskFree) &&
            (disk->Generation != 0) &&
            disk->ChildReported &&
            !disk->ChildMissing) {
            keys[count].DiskId = disk->Id;
            keys[count].Generation = disk->Generation;
            count++;
        }
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);

    for (index = 0; index < count; index++) {
        ControlBusMarkChildMissing(Device, keys[index].DiskId,
                                   keys[index].Generation);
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

    /* Attach the PDO to the disk node the description names. */
    session = ControlBusReferenceSession(device);
    if (session != NULL) {
        PCONTROL_DISK disk;

        KeAcquireSpinLock(&session->Lock, &oldIrql);
        disk = ControlBusFindDiskLocked(session,
                                        description->DiskId,
                                        description->Generation);
        if ((disk != NULL) &&
            ((disk->Phase == ControlDiskStarting) ||
             (disk->Phase == ControlDiskConfiguring))) {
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

            if ((disk->Phase == ControlDiskStarting) ||
                (disk->Phase == ControlDiskConfiguring)) {
                /* The create transaction owns the row; settle its wait. */
                if (!disk->StartSettled) {
                    disk->StartSettled = TRUE;
                    disk->StartStatus = STATUS_DEVICE_NOT_READY;
                }
            } else if ((disk->Phase == ControlDiskReady) ||
                       (disk->Phase == ControlDiskStopping) ||
                       (disk->Phase == ControlDiskEjectPending)) {
                /*
                 * The child went away without a command from this driver.
                 * Claim the row for the finalize work item; the teardown
                 * itself runs there, counted in ControlOps, so close can wait
                 * for it like any other transaction.
                 */
                external = TRUE;
                disk->Phase = ControlDiskRemoving;
                disk->StopKind = ControlStopExternal;
            }

            /*
             * Keep MiniportDeviceObject: ControlMiniportClose takes and
             * releases that reference exactly once on the teardown path.
             * Only the submission surface is withdrawn here.
             */
            disk->ChildPdo = NULL;
            disk->SubmitRoutine = 0;
            disk->MiniportContext = 0;
            disk->EndpointAttached = FALSE;
            disk->EventArmed = FALSE;
        }
        KeReleaseSpinLock(&session->Lock, oldIrql);

        if (matched) {
            /*
             * No submission may still be inside the adapter when its device
             * object reference is dropped. The cleanup callback may run at
             * DISPATCH, so only wait where that is legal; a removal
             * transaction has already waited before it marked the child
             * missing, which is the normal path.
             */
            if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
                ControlDiskWaitSubmits(disk);
            }
            KeSetEvent(&disk->StartEvent, IO_NO_INCREMENT, FALSE);
            KeSetEvent(&disk->ChildGoneEvent, IO_NO_INCREMENT, FALSE);
            /* A create waiting for PrepareReady must not outlive its child. */
            KeSetEvent(&disk->PrepareArriveEvent, IO_NO_INCREMENT, FALSE);

            if (external && (disk->FinalizeWorkItem != NULL)) {
                ControlGetDiskWorkContext(disk->FinalizeWorkItem)->Generation =
                    childContext->Generation;
                WdfWorkItemEnqueue(disk->FinalizeWorkItem);
            }
        }

        ControlBusDereferenceSession(session);
    }
}
