/*++
    device/friendly_name.c - pending disk friendly names.

    The application writes the name into CreateDisk; the KMDF registers it
    before forwarding the command and revokes it if the create fails or the
    disk is removed. The name is applied when the disk PDO's interface
    arrives: the instance part of the symbolic link ends in the Path, Target
    and Lun bytes, written as hex, and only path 0 / lun 0 / target <= 254 is
    ours.
--*/

#include "../core/defs.h"
#include "device.h"
#include "friendly_name.h"

/* ntifs.h 才有；这里只用到这一个原型，就地声明，不把整个 ntifs 拖进来。 */
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSYSAPI
PDEVICE_OBJECT
NTAPI
IoGetDeviceAttachmentBaseRef(
    _In_ PDEVICE_OBJECT DeviceObject);

static const DEVPROPKEY CONTROL_DEVPKEY_DEVICE_FRIENDLY_NAME = {
    { 0xa45c254e, 0xdf1c, 0x4efd,
      { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } },
    14
};

/* "SCSI#DISK&VEN_ZIGHTCH&PROD_YUMEDISK" */
static const WCHAR CONTROL_DISK_INSTANCE_PREFIX[] =
    L"SCSI#DISK&VEN_ZIGHTCH&PROD_YUMEDISK";

static
WCHAR
ControlFriendlyNameUpcase(
    _In_ WCHAR Character)
{
    if ((Character >= L'a') && (Character <= L'z')) {
        return (WCHAR)(Character - L'a' + L'A');
    }
    return Character;
}

static
BOOLEAN
ControlFriendlyNameHexByte(
    _In_ const WCHAR *Text,
    _Out_ PUCHAR Value)
{
    UCHAR high;
    UCHAR low;

    if ((Text[0] >= L'0') && (Text[0] <= L'9')) {
        high = (UCHAR)(Text[0] - L'0');
    } else if ((ControlFriendlyNameUpcase(Text[0]) >= L'A') &&
               (ControlFriendlyNameUpcase(Text[0]) <= L'F')) {
        high = (UCHAR)(ControlFriendlyNameUpcase(Text[0]) - L'A' + 10);
    } else {
        return FALSE;
    }

    if ((Text[1] >= L'0') && (Text[1] <= L'9')) {
        low = (UCHAR)(Text[1] - L'0');
    } else if ((ControlFriendlyNameUpcase(Text[1]) >= L'A') &&
               (ControlFriendlyNameUpcase(Text[1]) <= L'F')) {
        low = (UCHAR)(ControlFriendlyNameUpcase(Text[1]) - L'A' + 10);
    } else {
        return FALSE;
    }

    *Value = (UCHAR)((high << 4) | low);
    return TRUE;
}

static
BOOLEAN
ControlFriendlyNameParseTarget(
    _In_ PUNICODE_STRING Link,
    _Out_ PULONG TargetId)
{
    const ULONG prefixLength =
        (ULONG)(sizeof(CONTROL_DISK_INSTANCE_PREFIX) / sizeof(WCHAR)) - 1;
    const WCHAR *text = Link->Buffer;
    ULONG characters = Link->Length / sizeof(WCHAR);
    ULONG start = 0;
    ULONG end;
    ULONG index;
    ULONG tail;
    UCHAR path;
    UCHAR target;
    UCHAR lun;

    if (characters < (prefixLength + 6)) {
        return FALSE;
    }

    /* Skip "\\?\" or "\??\". */
    if ((characters >= 4) &&
        (text[0] == L'\\') &&
        ((text[1] == L'\\') || (text[1] == L'?')) &&
        (text[2] == L'?') &&
        (text[3] == L'\\')) {
        start = 4;
    }

    /* The trailing "#{guid}" marks the end of the device path. */
    end = characters;
    for (index = characters; index > start; index--) {
        if (text[index - 1] == L'#') {
            end = index - 1;
            break;
        }
    }
    if ((end <= start) || ((end - start) < (prefixLength + 6))) {
        return FALSE;
    }

    for (index = 0; index < prefixLength; index++) {
        if (ControlFriendlyNameUpcase(text[start + index]) !=
            CONTROL_DISK_INSTANCE_PREFIX[index]) {
            return FALSE;
        }
    }

    /* The instance part ends with Path, Target and Lun, one hex byte each. */
    tail = end - 6;
    if (!ControlFriendlyNameHexByte(&text[tail], &path) ||
        !ControlFriendlyNameHexByte(&text[tail + 2], &target) ||
        !ControlFriendlyNameHexByte(&text[tail + 4], &lun)) {
        return FALSE;
    }

    if ((path != 0) || (lun != 0) || (target > YUMEDISK_MAX_USABLE_TARGET_ID)) {
        return FALSE;
    }

    *TargetId = target;
    return TRUE;
}

static
NTSTATUS
ControlFriendlyNameCallback(
    _In_ PVOID NotificationStructure,
    _Inout_opt_ PVOID Context)
{
    PDEVICE_INTERFACE_CHANGE_NOTIFICATION notification;
    PCTRL_DEVICE device;
    ULONG targetId;
    ULONG length;
    WCHAR name[YUMEDISK_FRIENDLY_NAME_MAX_CHARS];
    KIRQL oldIrql;
    PFILE_OBJECT fileObject = NULL;
    PDEVICE_OBJECT deviceObject = NULL;
    PDEVICE_OBJECT pdo = NULL;
    NTSTATUS status;

    if ((NotificationStructure == NULL) || (Context == NULL)) {
        return STATUS_SUCCESS;
    }

    notification = (PDEVICE_INTERFACE_CHANGE_NOTIFICATION)NotificationStructure;
    if (notification->Size < sizeof(DEVICE_INTERFACE_CHANGE_NOTIFICATION)) {
        return STATUS_SUCCESS;
    }
    if (!RtlEqualMemory(&notification->Event,
                        &CONTROL_GUID_INTERFACE_ARRIVAL,
                        sizeof(GUID))) {
        return STATUS_SUCCESS;
    }
    if (!RtlEqualMemory(&notification->InterfaceClassGuid,
                        &CONTROL_GUID_DISK_INTERFACE,
                        sizeof(GUID))) {
        return STATUS_SUCCESS;
    }
    if (notification->SymbolicLinkName == NULL) {
        return STATUS_SUCCESS;
    }
    if (!ControlFriendlyNameParseTarget(notification->SymbolicLinkName,
                                        &targetId)) {
        return STATUS_SUCCESS;
    }

    device = (PCTRL_DEVICE)Context;

    KeAcquireSpinLock(&device->Targets[targetId].Lock, &oldIrql);
    if (!device->Targets[targetId].NamePending) {
        KeReleaseSpinLock(&device->Targets[targetId].Lock, oldIrql);
        return STATUS_SUCCESS;
    }
    RtlCopyMemory(name,
                  device->Targets[targetId].FriendlyName,
                  sizeof(name));
    KeReleaseSpinLock(&device->Targets[targetId].Lock, oldIrql);

    status = IoGetDeviceObjectPointer(notification->SymbolicLinkName,
                                      FILE_READ_ATTRIBUTES,
                                      &fileObject,
                                      &deviceObject);
    if (!NT_SUCCESS(status)) {
        return STATUS_SUCCESS;
    }

    length = 0;
    while ((length < YUMEDISK_FRIENDLY_NAME_MAX_CHARS) &&
           (name[length] != L'\0')) {
        length++;
    }

    /* 设备接口拿到的是栈顶的 FDO，而 IoSetDevicePropertyData 要求传 PDO；
       传 FDO 会被 PnP 判成非法 PDO（bugcheck 0xCA, 参数1=2）。 */
    pdo = IoGetDeviceAttachmentBaseRef(deviceObject);
    if (pdo != NULL) {
        (VOID)IoSetDevicePropertyData(pdo,
                                      &CONTROL_DEVPKEY_DEVICE_FRIENDLY_NAME,
                                      0,
                                      0,
                                      DEVPROP_TYPE_STRING,
                                      (length + 1) * sizeof(WCHAR),
                                      name);
        ObDereferenceObject(pdo);
    }

    ObDereferenceObject(fileObject);
    return STATUS_SUCCESS;
}

NTSTATUS
ControlFriendlyNameRegister(
    _In_ PCTRL_DEVICE Device)
{
    if (Device->DriverObject == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    return IoRegisterPlugPlayNotification(
        EventCategoryDeviceInterfaceChange,
        PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
        (PVOID)&CONTROL_GUID_DISK_INTERFACE,
        Device->DriverObject,
        ControlFriendlyNameCallback,
        Device,
        &Device->NotificationEntry);
}

VOID
ControlFriendlyNameUnregister(
    _In_ PCTRL_DEVICE Device)
{
    if (Device->NotificationEntry != NULL) {
        (VOID)IoUnregisterPlugPlayNotificationEx(Device->NotificationEntry);
        Device->NotificationEntry = NULL;
    }
}

VOID
ControlFriendlyNamePrepare(
    _In_ PCTRL_DEVICE Device,
    _In_ ULONG TargetId,
    _In_ const WCHAR *Name)
{
    KIRQL oldIrql;

    if (TargetId >= YUMEDISK_MAX_TARGETS) {
        return;
    }

    KeAcquireSpinLock(&Device->Targets[TargetId].Lock, &oldIrql);
    if (Name[0] != L'\0') {
        /* One fixed-size name field; the payload's last character is checked
           to be NUL before this call, so the copy is bounded and terminated. */
        RtlCopyMemory(Device->Targets[TargetId].FriendlyName,
                      Name,
                      YUMEDISK_FRIENDLY_NAME_MAX_CHARS * sizeof(WCHAR));
        Device->Targets[TargetId].NamePending = TRUE;
    } else {
        Device->Targets[TargetId].NamePending = FALSE;
    }
    KeReleaseSpinLock(&Device->Targets[TargetId].Lock, oldIrql);
}

VOID
ControlFriendlyNameCancel(
    _In_ PCTRL_DEVICE Device,
    _In_ ULONG TargetId)
{
    KIRQL oldIrql;

    if (TargetId >= YUMEDISK_MAX_TARGETS) {
        return;
    }

    KeAcquireSpinLock(&Device->Targets[TargetId].Lock, &oldIrql);
    Device->Targets[TargetId].NamePending = FALSE;
    KeReleaseSpinLock(&Device->Targets[TargetId].Lock, oldIrql);
}

VOID
ControlFriendlyNameCancelAll(
    _In_ PCTRL_DEVICE Device)
{
    ULONG index;
    KIRQL oldIrql;

    /* Only the pending bit is cleared, one small field per target; the name
       buffer itself is never bulk-cleared under a spin lock. */
    for (index = 0; index < YUMEDISK_MAX_TARGETS; index++) {
        KeAcquireSpinLock(&Device->Targets[index].Lock, &oldIrql);
        Device->Targets[index].NamePending = FALSE;
        KeReleaseSpinLock(&Device->Targets[index].Lock, oldIrql);
    }
}
