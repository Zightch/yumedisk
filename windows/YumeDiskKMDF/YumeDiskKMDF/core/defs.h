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

/* Temporary measurement: QPC accumulators for the slot submission path, copied
   into the matching YUMEDISK_PATH_PROBE fields on a debug state query. See
   docs/tmp/todo-memory-disk-io-latency.md.

   Slot commands now reach the miniport through the direct control endpoint, so
   SubmitQueueTicks (work item queue latency) and IrpPrepTicks (IRP setup) stay
   zero, and CallDriverTicks measures the SubmitRoutine round trip instead of
   IoCallDriver. */
typedef struct _CTRL_PATH_PROBE {
    volatile LONG64 SlotSamples;
    volatile LONG64 SubmitQueueTicks;
    volatile LONG64 IrpPrepTicks;
    volatile LONG64 CallDriverTicks;
    volatile LONG64 CompletionTicks;
} CTRL_PATH_PROBE, *PCTRL_PATH_PROBE;

UINT64
ControlProbeQueryTicks(
    VOID
);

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
    /* 实验开关：允许第二个观察者句柄打开控制设备，只用于 E2 的拔出测试。
       来自服务 Parameters\TestObserverOpen，验证完成后删除。 */
    BOOLEAN TestObserverEnabled;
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
    volatile LONG State;
    PCTRL_TRANSPORT_RUNTIME TransportRuntime;
    PCTRL_ASYNC_SLOT_REQUEST PendingEventSlots[YUMEDISK_MAX_TARGETS];
    CTRL_PATH_PROBE PathProbe;
} CTRL_FILE_CONTEXT, *PCTRL_FILE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CTRL_DEVICE_CONTEXT, ControlGetContext);
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CTRL_FILE_CONTEXT, ControlGetFileContext);
