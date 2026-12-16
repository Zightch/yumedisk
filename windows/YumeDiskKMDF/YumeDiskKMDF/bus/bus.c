/*++
    bus/bus.c - dynamic child list, child PDO creation and the start
    observer.

    The child description carries the disk id and a generation, so a disk id
    that is released while its child is still being removed cannot collide
    with the next child that reuses the id.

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
#include "../session/session.h"
#include "../device/device.h"
#include "bus.h"
#include "disk.h"

#include <ntstrsafe.h>
#include <ntddstor.h>
#include <devpkey.h>
#include <wdmguid.h>

#define CONTROL_CHILD_HARDWARE_ID L"YumeDisk\\SCSIAdapter"

/* The default KMDF headers omit this declaration. */
NTSYSAPI PDEVICE_OBJECT NTAPI IoGetDeviceAttachmentBaseRef(_In_ PDEVICE_OBJECT DeviceObject);

typedef struct _CONTROL_CHILD_ID {
    WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER Header;
    ULONG DiskId;
    ULONG Reserved;
    ULONG64 Generation;
} CONTROL_CHILD_ID, *PCONTROL_CHILD_ID;

typedef struct _CONTROL_CHILD {
    PCONTROL_DEVICE Device;
    ULONG DiskId;
    ULONG64 Generation;
} CONTROL_CHILD, *PCONTROL_CHILD;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CONTROL_CHILD, ControlGetChildContext)

static EVT_WDF_CHILD_LIST_CREATE_DEVICE ControlEvtChildListCreateDevice;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP ControlBusChildCleanup;

static
PCONTROL_SESSION
ControlBusReferenceSession(
    _In_ PCONTROL_DEVICE Device)
{
    KIRQL oldIrql;
    PCONTROL_SESSION session;

    KeAcquireSpinLock(&Device->Lock, &oldIrql);
    session = Device->Session;
    if (session != NULL && Device->BusDetached) {
        session = NULL;
    }
    if (session != NULL) {
        ControlDrainAcquireLocked(&session->BusRefs);
    }
    KeReleaseSpinLock(&Device->Lock, oldIrql);

    return session;
}

static
VOID
ControlBusDereferenceSession(
    _In_ PCONTROL_SESSION Session)
{
    ControlDrainRelease(&Session->BusRefs);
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
    PCONTROL_DISK disk = ControlSessionFindDiskLocked(Session, DiskId);
    return (disk != NULL && disk->Generation == Generation) ? disk : NULL;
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
        if ((disk != NULL) && (disk->FriendlyName[0] != L'\0')) {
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

/* Caller holds Session->Lock. The PDO identifies an adapter even before the
   miniport has a configured unit. */
static PCONTROL_DISK
ControlBusFindByPdoLocked(_In_ PCONTROL_SESSION Session, _In_ PDEVICE_OBJECT Pdo,
                          _In_ CONTROL_DISK_PHASE Phase)
{
    ULONG index;
    for (index = 0; index < CONTROL_MAX_DISKS; ++index) {
        PCONTROL_DISK disk = &Session->Disks[index];
        if (disk->Phase == Phase && disk->ChildPdo == Pdo) {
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
    CONTROL_ENDPOINT endpoint = {0};
    PVOID buffer = NULL;
    PDEVICE_OBJECT fdo;
    PDEVICE_OBJECT base;
    PDEVICE_OBJECT pdo;
    NTSTATUS settleStatus;
    NTSTATUS status;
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
            endpoint.Submit = (PYUMEDISK_CONTROL_SUBMIT_ROUTINE)(ULONG_PTR)
                state->Endpoint.SubmitRoutine;
            endpoint.Context = state->Endpoint.MiniportContext;
            settleStatus = STATUS_SUCCESS;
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
        disk = ControlBusFindByPdoLocked(session, pdo, ControlDiskStarting);
        if ((disk != NULL) && (disk->StartStatus == STATUS_PENDING)) {
            disk->StartStatus = settleStatus;
            if (NT_SUCCESS(settleStatus)) {
                ObReferenceObject(fdo);
                disk->MiniportDeviceObject = fdo;
                disk->Endpoint = endpoint;
                disk->Phase = ControlDiskConfiguring;
            }
            /* Publish the result and wake the same generation atomically. */
            KeSetEvent(&disk->StartEvent, IO_NO_INCREMENT, FALSE);
        } else {
            disk = NULL;
        }
        KeReleaseSpinLock(&session->Lock, oldIrql);
        ControlBusDereferenceSession(session);
    }

    /* 没有本总线的盘行：让 miniport 去试下一个总线接口。 */
    WdfRequestComplete(Request,
                       (disk != NULL) ? STATUS_SUCCESS : STATUS_NOT_FOUND);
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
    disk = ControlBusFindByPdoLocked(session, pdo, ControlDiskConfiguring);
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

NTSTATUS
ControlBusInitialize(_In_ PCONTROL_DEVICE Device)
{
    WDF_CHILD_LIST_CONFIG config;
    WDF_CHILD_LIST_CONFIG_INIT(&config, sizeof(CONTROL_CHILD_ID),
                               ControlEvtChildListCreateDevice);
    return WdfChildListCreate(Device->Device, &config, WDF_NO_OBJECT_ATTRIBUTES,
                              &Device->ChildList);
}

/* WDF compares the full description. Zero its padding on both paths. */
static VOID
ControlBusInitChildId(_Out_ PCONTROL_CHILD_ID Description, _In_ ULONG DiskId,
                      _In_ ULONG64 Generation)
{
    RtlZeroMemory(Description, sizeof(*Description));
    WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER_INIT(&Description->Header,
                                                     sizeof(*Description));
    Description->DiskId = DiskId;
    Description->Generation = Generation;
}

NTSTATUS
ControlBusReportChild(_In_ PCONTROL_DEVICE Device, _In_ PCONTROL_DISK Disk)
{
    PCONTROL_SESSION session = Disk->Session;
    CONTROL_CHILD_ID description;
    KIRQL oldIrql;
    NTSTATUS status;

    /* Create owns this generation through the entire report. */
    ControlBusInitChildId(&description, Disk->Id, Disk->Generation);
    status = WdfChildListAddOrUpdateChildDescriptionAsPresent(
        Device->ChildList, &description.Header, NULL);
    if (NT_SUCCESS(status)) {
        KeAcquireSpinLock(&session->Lock, &oldIrql);
        NT_ASSERT(Disk->Generation == description.Generation);
        Disk->ChildListed = TRUE;
        KeReleaseSpinLock(&session->Lock, oldIrql);
    }
    return status;
}

/* The caller pins this session through the WDF call. A bus sweep can race
   row reuse, so only write back to the original generation. */
static VOID
ControlBusMarkChildMissing(_In_ PCONTROL_SESSION Session, _In_ ULONG DiskId,
                           _In_ ULONG64 Generation)
{
    PCONTROL_DEVICE device = ControlGetDeviceContext(Session->Device);
    CONTROL_CHILD_ID description;
    PCONTROL_DISK disk;
    KIRQL oldIrql;

    ControlBusInitChildId(&description, DiskId, Generation);
    (VOID)WdfChildListUpdateChildDescriptionAsMissing(device->ChildList, &description.Header);

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    disk = ControlBusFindDiskLocked(Session, DiskId, Generation);
    if (disk != NULL) {
        disk->ChildListed = FALSE;
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);
}

VOID
ControlBusRemoveChild(_In_ PCONTROL_DISK Disk, _In_ ULONG64 Generation)
{
    PCONTROL_SESSION session = Disk->Session;
    ULONG id = 0;
    KIRQL oldIrql;

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if ((Disk->Generation == Generation) && Disk->ChildListed) {
        id = Disk->Id;
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);

    if (id != 0) {
        ControlBusMarkChildMissing(session, id, Generation);
    }
}

VOID
ControlBusRemoveAllChildren(_In_ PCONTROL_DEVICE Device)
{
    struct { ULONG DiskId; ULONG64 Generation; } keys[CONTROL_MAX_DISKS];
    PCONTROL_SESSION session = ControlBusReferenceSession(Device);
    ULONG count = 0;
    ULONG index;
    KIRQL oldIrql;

    if (session == NULL) {
        return;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        PCONTROL_DISK disk = &session->Disks[index];
        if (disk->ChildListed) {
            keys[count].DiskId = disk->Id;
            keys[count].Generation = disk->Generation;
            count++;
        }
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);

    for (index = 0; index < count; index++) {
        ControlBusMarkChildMissing(session, keys[index].DiskId, keys[index].Generation);
    }
    ControlBusDereferenceSession(session);
}

static NTSTATUS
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
        goto failed;
    }
    RtlInitUnicodeString(&instanceId, instanceBuffer);

    /* The device id is what makes PnP build a devnode for the child; the
       hardware id is the INF match key. */
    status = WdfPdoInitAssignDeviceID(ChildInit, &hardwareId);
    if (!NT_SUCCESS(status)) {
        goto failed;
    }

    status = WdfPdoInitAddHardwareID(ChildInit, &hardwareId);
    if (!NT_SUCCESS(status)) {
        goto failed;
    }

    status = WdfPdoInitAssignInstanceID(ChildInit, &instanceId);
    if (!NT_SUCCESS(status)) {
        goto failed;
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CONTROL_CHILD);
    attributes.EvtCleanupCallback = ControlBusChildCleanup;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;

    /* Reserve before creating the PDO. A stale description may arrive after
       rollback, so check both the owner and generation before taking a count. */
    status = STATUS_NO_SUCH_DEVICE;
    KeAcquireSpinLock(&device->Lock, &oldIrql);
    session = device->Session;
    if (device->HardwareReady && device->Admission == ControlDeviceActive && session != NULL) {
        PCONTROL_DISK row;
        KeAcquireSpinLockAtDpcLevel(&session->Lock);
        row = ControlBusFindDiskLocked(session, description->DiskId, description->Generation);
        if (row != NULL && row->Phase == ControlDiskStarting && row->StartStatus == STATUS_PENDING) {
            ++device->ChildCount;
            status = STATUS_SUCCESS;
        }
        KeReleaseSpinLockFromDpcLevel(&session->Lock);
    }
    KeReleaseSpinLock(&device->Lock, oldIrql);
    if (!NT_SUCCESS(status)) {
        goto failed;
    }

    status = WdfDeviceCreate(&ChildInit, &attributes, &child);
    if (!NT_SUCCESS(status)) {
        ControlDeviceReleaseChild(device);
        goto failed;
    }

    childContext = ControlGetChildContext(child);
    childContext->Device = device;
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

failed:
    /* No PDO exists to deliver ChildCleanup. Settle only this generation. */
    session = ControlBusReferenceSession(device);
    if (session != NULL) {
        PCONTROL_DISK row;
        KeAcquireSpinLock(&session->Lock, &oldIrql);
        row = ControlBusFindDiskLocked(session, description->DiskId, description->Generation);
        if (row && row->Phase == ControlDiskStarting && row->StartStatus == STATUS_PENDING) {
            row->StartStatus = status;
            KeSetEvent(&row->StartEvent, IO_NO_INCREMENT, FALSE);
        }
        KeReleaseSpinLock(&session->Lock, oldIrql);
        ControlBusDereferenceSession(session);
    }
    return status;
}

static VOID
ControlBusChildCleanup(
    _In_ WDFOBJECT Object)
{
    PCONTROL_CHILD childContext;
    PCONTROL_DEVICE device;
    PCONTROL_SESSION session;
    PCONTROL_DISK disk = NULL;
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
        if ((disk != NULL) && (disk->ChildDevice == (WDFDEVICE)Object)) {
            disk->ChildGone = TRUE;

            if ((disk->Phase == ControlDiskStarting) ||
                (disk->Phase == ControlDiskConfiguring)) {
                /* The create transaction owns the row; settle its wait. */
                if (disk->StartStatus == STATUS_PENDING) {
                    disk->StartStatus = STATUS_DEVICE_NOT_READY;
                }
            } else if (ControlDiskIsPublishedLocked(disk)) {
                ControlDiskExternalRemovalLocked(disk);
            }

            /*
             * Keep MiniportDeviceObject: ControlMiniportClose takes and
             * releases that reference exactly once on the teardown path.
             * Only the submission surface is withdrawn here.
             */
            disk->ChildPdo = NULL;
            RtlZeroMemory(&disk->Endpoint, sizeof(disk->Endpoint));
            /* Signal under the identity lock. A detached row can now be
               recycled without waiting for the PDO or this callback to exit.
               Only the teardown owner drains SubmitRefs and drops the FDO. */
            KeSetEvent(&disk->StartEvent, IO_NO_INCREMENT, FALSE);
            KeSetEvent(&disk->PrepareArriveEvent, IO_NO_INCREMENT, FALSE);
            KeSetEvent(&disk->ChildGoneEvent, IO_NO_INCREMENT, FALSE);
        }
        KeReleaseSpinLock(&session->Lock, oldIrql);
        ControlBusDereferenceSession(session);
    }
    ControlDeviceReleaseChild(device);
}
