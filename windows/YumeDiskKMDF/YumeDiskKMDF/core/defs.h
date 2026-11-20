#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "..\..\..\shared\yumedisk_proto.h"

#define DRIVER_NAME "YumeDiskKMDF"
#define MEM_TAG 'KDmY'

typedef enum _CTRL_SESSION_STATE {
    CtrlSessionStateInvalid = 0,
    CtrlSessionStateActive = 1,
    CtrlSessionStateLocked = 2,
    CtrlSessionStateClosing = 3,
    CtrlSessionStateClosed = 4
} CTRL_SESSION_STATE;

typedef struct _CTRL_TRANSPORT_RUNTIME CTRL_TRANSPORT_RUNTIME, *PCTRL_TRANSPORT_RUNTIME;
typedef struct _CTRL_ASYNC_SLOT_REQUEST CTRL_ASYNC_SLOT_REQUEST, *PCTRL_ASYNC_SLOT_REQUEST;

typedef struct _CTRL_FRIENDLY_NAME_PENDING {
    BOOLEAN Active;
    WCHAR Name[YUMEDISK_FRIENDLY_NAME_MAX_CHARS];
} CTRL_FRIENDLY_NAME_PENDING, *PCTRL_FRIENDLY_NAME_PENDING;

typedef struct _CTRL_DEVICE_CONTEXT {
    WDFSPINLOCK OpenLock;
    WDFSPINLOCK FriendlyNameLock;
    PVOID FriendlyNameNotification;
    LONG OpenCount;
    WDFFILEOBJECT OpenFileObject;
    CTRL_FRIENDLY_NAME_PENDING FriendlyNames[YUMEDISK_MAX_TARGETS];
} CTRL_DEVICE_CONTEXT, *PCTRL_DEVICE_CONTEXT;

typedef struct _CTRL_FILE_CONTEXT {
    WDFWAITLOCK SessionLock;
    WDFTIMER WatchdogTimer;
    WDFSPINLOCK PendingEventSlotLock;
    HANDLE MiniportHandle;
    PFILE_OBJECT MiniportFileObject;
    PDEVICE_OBJECT MiniportDeviceObject;
    /* Direct control endpoint taken out of the miniport by
       ControlAttachMiniportEndpoint. Slot commands travel through the routine
       pointer instead of an IRP through the storage stack; both fields are zero
       until the attach succeeds. */
    UINT64 ControlSubmitRoutine;
    UINT64 ControlMiniportContext;
    UINT64 SessionId;
    LONGLONG LastHeartbeatTick;
    KEVENT InFlightZeroEvent;
    volatile LONG InFlightRequestCount;
    KEVENT PendingSlotZeroEvent;
    volatile LONG PendingSlotCount;
    /* owner 完成关闭后置位；后到的关闭入口在这里等，受同一关闭预算约束。 */
    KEVENT CloseDoneEvent;
    volatile LONG State;
    PCTRL_TRANSPORT_RUNTIME TransportRuntime;
    PCTRL_ASYNC_SLOT_REQUEST PendingEventSlots[YUMEDISK_MAX_TARGETS];
} CTRL_FILE_CONTEXT, *PCTRL_FILE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CTRL_DEVICE_CONTEXT, ControlGetContext);
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CTRL_FILE_CONTEXT, ControlGetFileContext);
