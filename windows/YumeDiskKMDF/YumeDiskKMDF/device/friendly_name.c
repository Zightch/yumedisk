#include "friendly_name.h"

NTSYSAPI
PDEVICE_OBJECT
NTAPI
IoGetDeviceAttachmentBaseRef(
    _In_ PDEVICE_OBJECT DeviceObject
);

static const DEVPROPKEY ControlFriendlyNameKey = {
    { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } },
    14
};

static const DEVPROPKEY ControlInstanceIdKey = {
    { 0x78c34fc8, 0x104a, 0x4aca, { 0x9e, 0xa4, 0x52, 0x4d, 0x52, 0x99, 0x6e, 0x57 } },
    256
};

static const GUID ControlDiskInterfaceGuid = {
    0x53f56307, 0xb6bf, 0x11d0,
    { 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b }
};

// Matches GUID_DEVICE_INTERFACE_ARRIVAL in the WDK shared\wdmguid.h.
static const GUID ControlInterfaceArrivalGuid = {
    0xcb3a4004, 0x46f0, 0x11d0,
    { 0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f }
};

static const WCHAR ControlYumeDiskInstancePrefix[] =
    L"SCSI\\DISK&VEN_ZIGHTCH&PROD_YUMEDISK\\";

static
BOOLEAN
ControlFriendlyNameEqualGuid(
    _In_ const GUID* Left,
    _In_ const GUID* Right
)
{
    return RtlEqualMemory(Left, Right, sizeof(GUID)) ? TRUE : FALSE;
}

static
BOOLEAN
ControlFriendlyNameHexValue(
    _In_ WCHAR Character,
    _Out_ PUCHAR Value
)
{
    if (Character >= L'0' && Character <= L'9') {
        *Value = (UCHAR)(Character - L'0');
        return TRUE;
    }

    if (Character >= L'A' && Character <= L'F') {
        *Value = (UCHAR)(Character - L'A' + 10);
        return TRUE;
    }

    if (Character >= L'a' && Character <= L'f') {
        *Value = (UCHAR)(Character - L'a' + 10);
        return TRUE;
    }

    return FALSE;
}

static
BOOLEAN
ControlFriendlyNameHexByte(
    _In_ const WCHAR* Characters,
    _Out_ PUCHAR Value
)
{
    UCHAR high;
    UCHAR low;

    if (!ControlFriendlyNameHexValue(Characters[0], &high) ||
        !ControlFriendlyNameHexValue(Characters[1], &low)) {
        return FALSE;
    }

    *Value = (UCHAR)((high << 4) | low);
    return TRUE;
}

static
BOOLEAN
ControlFriendlyNameGetTargetId(
    _In_ PDEVICE_OBJECT Pdo,
    _Out_ PULONG TargetId
)
{
    WCHAR instanceId[512];
    UNICODE_STRING instance;
    UNICODE_STRING prefix;
    ULONG requiredSize;
    DEVPROPTYPE propertyType;
    ULONG characterCount;
    UCHAR path;
    UCHAR target;
    UCHAR lun;
    NTSTATUS status;

    RtlZeroMemory(instanceId, sizeof(instanceId));
    requiredSize = 0;
    propertyType = DEVPROP_TYPE_EMPTY;
    status = IoGetDevicePropertyData(
        Pdo,
        &ControlInstanceIdKey,
        LOCALE_NEUTRAL,
        0,
        sizeof(instanceId),
        instanceId,
        &requiredSize,
        &propertyType);
    if (!NT_SUCCESS(status) || propertyType != DEVPROP_TYPE_STRING) {
        return FALSE;
    }

    instanceId[(RTL_NUMBER_OF(instanceId) - 1u)] = L'\0';
    RtlInitUnicodeString(&instance, instanceId);
    RtlInitUnicodeString(&prefix, (PWSTR)ControlYumeDiskInstancePrefix);
    if (!RtlPrefixUnicodeString(&prefix, &instance, TRUE)) {
        return FALSE;
    }

    // SCSI disk instance IDs end with Path, Target, and Lun as hex bytes.
    characterCount = instance.Length / sizeof(WCHAR);
    if (characterCount < RTL_NUMBER_OF(L"000000") ||
        instance.Buffer[characterCount - 7u] != L'&') {
        return FALSE;
    }

    if (!ControlFriendlyNameHexByte(&instance.Buffer[characterCount - 6u], &path) ||
        !ControlFriendlyNameHexByte(&instance.Buffer[characterCount - 4u], &target) ||
        !ControlFriendlyNameHexByte(&instance.Buffer[characterCount - 2u], &lun) ||
        path != 0u ||
        lun != 0u ||
        target > YUMEDISK_MAX_USABLE_TARGET_ID) {
        return FALSE;
    }

    *TargetId = target;
    return TRUE;
}

static
VOID
ControlFriendlyNameApplyInterface(
    _Inout_ PCTRL_DEVICE_CONTEXT Context,
    _In_ PUNICODE_STRING SymbolicLinkName
)
{
    WCHAR name[YUMEDISK_FRIENDLY_NAME_MAX_CHARS];
    PFILE_OBJECT fileObject;
    PDEVICE_OBJECT interfaceDeviceObject;
    PDEVICE_OBJECT pdo;
    ULONG targetId;
    ULONG characterCount;
    UNICODE_STRING value;
    NTSTATUS status;

    fileObject = NULL;
    interfaceDeviceObject = NULL;
    pdo = NULL;
    if (SymbolicLinkName == NULL) {
        return;
    }

    status = IoGetDeviceObjectPointer(
        SymbolicLinkName,
        FILE_READ_ATTRIBUTES,
        &fileObject,
        &interfaceDeviceObject);
    if (!NT_SUCCESS(status)) {
        return;
    }

    pdo = IoGetDeviceAttachmentBaseRef(interfaceDeviceObject);
    ObDereferenceObject(fileObject);
    if (pdo == NULL || !ControlFriendlyNameGetTargetId(pdo, &targetId)) {
        if (pdo != NULL) {
            ObDereferenceObject(pdo);
        }
        return;
    }

    RtlZeroMemory(name, sizeof(name));
    WdfSpinLockAcquire(Context->FriendlyNameLock);
    if (!Context->FriendlyNames[targetId].Active) {
        WdfSpinLockRelease(Context->FriendlyNameLock);
        ObDereferenceObject(pdo);
        return;
    }

    RtlCopyMemory(name, Context->FriendlyNames[targetId].Name, sizeof(name));
    RtlZeroMemory(&Context->FriendlyNames[targetId], sizeof(Context->FriendlyNames[targetId]));
    WdfSpinLockRelease(Context->FriendlyNameLock);

    characterCount = 0;
    while (characterCount < YUMEDISK_FRIENDLY_NAME_MAX_CHARS && name[characterCount] != L'\0') {
        characterCount += 1u;
    }

    if (characterCount != 0u && characterCount < YUMEDISK_FRIENDLY_NAME_MAX_CHARS) {
        value.Buffer = name;
        value.Length = (USHORT)(characterCount * sizeof(WCHAR));
        value.MaximumLength = (USHORT)((characterCount + 1u) * sizeof(WCHAR));
        (void)IoSetDevicePropertyData(
            pdo,
            &ControlFriendlyNameKey,
            LOCALE_NEUTRAL,
            0,
            DEVPROP_TYPE_STRING,
            (ULONG)value.MaximumLength,
            value.Buffer);
    }

    ObDereferenceObject(pdo);
}

static
NTSTATUS
NTAPI
ControlFriendlyNameNotification(
    _In_ PVOID NotificationStructure,
    _In_opt_ PVOID Context
)
{
    PDEVICE_INTERFACE_CHANGE_NOTIFICATION notification;

    notification = (PDEVICE_INTERFACE_CHANGE_NOTIFICATION)NotificationStructure;
    if (Context == NULL || notification == NULL ||
        notification->SymbolicLinkName == NULL ||
        !ControlFriendlyNameEqualGuid(
            &notification->InterfaceClassGuid,
            &ControlDiskInterfaceGuid) ||
        !ControlFriendlyNameEqualGuid(
            &notification->Event,
            &ControlInterfaceArrivalGuid)) {
        return STATUS_SUCCESS;
    }

    ControlFriendlyNameApplyInterface(
        (PCTRL_DEVICE_CONTEXT)Context,
        notification->SymbolicLinkName);
    return STATUS_SUCCESS;
}

VOID
ControlFriendlyNameInitialize(
    _Inout_ PCTRL_DEVICE_CONTEXT Context
)
{
    if (Context->FriendlyNameLock != NULL) {
        WdfSpinLockAcquire(Context->FriendlyNameLock);
        RtlZeroMemory(Context->FriendlyNames, sizeof(Context->FriendlyNames));
        Context->FriendlyNameNotification = NULL;
        WdfSpinLockRelease(Context->FriendlyNameLock);
    }
}

NTSTATUS
ControlFriendlyNameRegister(
    _Inout_ PCTRL_DEVICE_CONTEXT Context,
    _In_ PDRIVER_OBJECT DriverObject
)
{
    if (Context->FriendlyNameLock == NULL || DriverObject == NULL) {
        return STATUS_NOT_SUPPORTED;
    }

    return IoRegisterPlugPlayNotification(
        EventCategoryDeviceInterfaceChange,
        PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
        (PVOID)&ControlDiskInterfaceGuid,
        DriverObject,
        ControlFriendlyNameNotification,
        Context,
        &Context->FriendlyNameNotification);
}

VOID
ControlFriendlyNameUnregister(
    _Inout_ PCTRL_DEVICE_CONTEXT Context
)
{
    PVOID notification;

    if (Context->FriendlyNameLock == NULL) {
        return;
    }

    WdfSpinLockAcquire(Context->FriendlyNameLock);
    notification = Context->FriendlyNameNotification;
    Context->FriendlyNameNotification = NULL;
    WdfSpinLockRelease(Context->FriendlyNameLock);

    if (notification != NULL) {
        /* WDK: IoUnregisterPlugPlayNotification 不同步，回调可能在它返回之后
           仍在运行，那样 device context 被删除后回调就会踩到已释放内存。
           Ex 版本保证返回后不再有回调，清理依赖的正是这条保证。 */
        (VOID)IoUnregisterPlugPlayNotificationEx(notification);
    }
}

VOID
ControlFriendlyNamePrepare(
    _Inout_ PCTRL_DEVICE_CONTEXT Context,
    _In_ const YUMEDISK_CREATE_DISK* Request
)
{
    if (Context->FriendlyNameLock == NULL || Request == NULL ||
        Request->TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
        return;
    }

    WdfSpinLockAcquire(Context->FriendlyNameLock);
    RtlZeroMemory(
        &Context->FriendlyNames[Request->TargetId],
        sizeof(Context->FriendlyNames[Request->TargetId]));
    if (Request->FriendlyName[0] != L'\0') {
        RtlCopyMemory(
            Context->FriendlyNames[Request->TargetId].Name,
            Request->FriendlyName,
            sizeof(Context->FriendlyNames[Request->TargetId].Name));
        Context->FriendlyNames[Request->TargetId].Active = TRUE;
    }
    WdfSpinLockRelease(Context->FriendlyNameLock);
}

VOID
ControlFriendlyNameCancelTarget(
    _Inout_ PCTRL_DEVICE_CONTEXT Context,
    _In_ UINT32 TargetId
)
{
    if (Context->FriendlyNameLock == NULL || TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
        return;
    }

    WdfSpinLockAcquire(Context->FriendlyNameLock);
    RtlZeroMemory(&Context->FriendlyNames[TargetId], sizeof(Context->FriendlyNames[TargetId]));
    WdfSpinLockRelease(Context->FriendlyNameLock);
}

VOID
ControlFriendlyNameCancelAll(
    _Inout_ PCTRL_DEVICE_CONTEXT Context
)
{
    if (Context->FriendlyNameLock == NULL) {
        return;
    }

    WdfSpinLockAcquire(Context->FriendlyNameLock);
    RtlZeroMemory(Context->FriendlyNames, sizeof(Context->FriendlyNames));
    WdfSpinLockRelease(Context->FriendlyNameLock);
}
