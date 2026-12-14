#pragma once

#include "../core/defs.h"

/*
 * One storport miniport instance per child adapter. The endpoint and the
 * storport device object arrive in the child's own start report
 * (IOCTL_YUMEDISK_ADAPTER_STATE); the bus never enumerates or polls storport
 * interfaces, and no control command goes through IOCTL_SCSI_MINIPORT.
 *
 * The row's device object reference is dropped by ControlMiniportClose. No
 * file object is ever held: an open file object would veto an external PnP
 * removal of the adapter.
 */
VOID
ControlMiniportClose(
    _In_ PCONTROL_DISK Disk);
