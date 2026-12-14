/*++
    transport/miniport.c - 子适配器设备对象引用的持有与释放。

    控制端点在子设备的启动上报（IOCTL_YUMEDISK_ADAPTER_STATE）里交出；
    transport/slot.c 直接调用上报里的 SubmitRoutine，不经过 StorPort
    IOCTL。这一层只负责让 storport FDO 在被直连调用之前一直存活，直到该盘
    拆除流水线调用 ControlMiniportClose。

    不持有 file object：打开的文件对象会阻止子适配器的外部 PnP 移除。
--*/

#include "../core/defs.h"

VOID
ControlMiniportClose(
    _In_ PCONTROL_DISK Disk)
{
    PDEVICE_OBJECT deviceObject = NULL;
    KIRQL oldIrql;

    /*
     * The child cleanup callback may race this path on an external removal;
     * the reference is taken out of the row exactly once under the session
     * lock, so it can never be dereferenced twice.
     */
    if (Disk->Session != NULL) {
        KeAcquireSpinLock(&Disk->Session->Lock, &oldIrql);
        deviceObject = Disk->MiniportDeviceObject;
        Disk->MiniportDeviceObject = NULL;
        KeReleaseSpinLock(&Disk->Session->Lock, oldIrql);
    } else {
        deviceObject = Disk->MiniportDeviceObject;
        Disk->MiniportDeviceObject = NULL;
    }

    if (deviceObject != NULL) {
        ObDereferenceObject(deviceObject);
    }
}
