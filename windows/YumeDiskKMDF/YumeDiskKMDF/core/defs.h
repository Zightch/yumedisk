#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "..\..\..\shared\yumedisk_proto.h"

#define DRIVER_NAME "YumeDiskKMDF"
#define MEM_TAG 'KDmY'

typedef enum _CTRL_SESSION_STATE {
    CtrlSessionStateInvalid = 0,
    CtrlSessionStateActive = 1,
    CtrlSessionStateClosing = 2,
    CtrlSessionStateClosed = 3
} CTRL_SESSION_STATE;

typedef struct _CTRL_TRANSPORT_RUNTIME CTRL_TRANSPORT_RUNTIME, *PCTRL_TRANSPORT_RUNTIME;
typedef struct _CTRL_ASYNC_SLOT_REQUEST CTRL_ASYNC_SLOT_REQUEST, *PCTRL_ASYNC_SLOT_REQUEST;

typedef struct _CTRL_FRIENDLY_NAME_PENDING {
    BOOLEAN Active;
    WCHAR Name[YUMEDISK_FRIENDLY_NAME_MAX_CHARS];
} CTRL_FRIENDLY_NAME_PENDING, *PCTRL_FRIENDLY_NAME_PENDING;

/* A sentinel for "wait until the event is signalled, with no deadline". The
   value is deliberately outside the millisecond range so every wait helper can
   tell it apart from 0 (poll once) and from a real timeout. */
#define CTRL_WAIT_INFINITE_MS MAXULONG

/* Debug-only close-failure snapshot. A production build never triggers a
   bugcheck of its own; the compiled-out checks leave the close thread waiting
   until the owner account is settled, which turns a driver bug into a visible
   hang instead of a silent leak. */
#define CTRL_CLOSE_FAULT_SIGNATURE 'YDCF'
#define CTRL_CLOSE_BUGCHECK_CODE 0xE2u

typedef enum _CTRL_CLOSE_FAULT_REASON {
    CtrlCloseFaultTimeout = 0,
    CtrlCloseFaultResidual = 1,
    CtrlCloseFaultUnsafeFailure = 2
} CTRL_CLOSE_FAULT_REASON;

typedef enum _CTRL_CLOSE_FAULT_STAGE {
    CtrlCloseStageNone = 0,
    CtrlCloseStageCleanupSend = 1,
    CtrlCloseStageInFlightDrain = 2,
    CtrlCloseStageSlotDrain = 3,
    CtrlCloseStageRuntimeStop = 4,
    CtrlCloseStageDetachHandle = 5,
    CtrlCloseStageOwnerWait = 6
} CTRL_CLOSE_FAULT_STAGE;

typedef struct _CTRL_CLOSE_FAULT {
    ULONG Signature;
    ULONG Version;
    ULONG Reason;
    ULONG Stage;
    ULONG Source;
    ULONG TargetId;
    UINT64 SessionId;
    LONG PendingSlotCount;
    LONG InFlightRequestCount;
    LONG ActiveCount;
    NTSTATUS LastStatus;
    LONGLONG Tick;
} CTRL_CLOSE_FAULT, *PCTRL_CLOSE_FAULT;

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
    /* owner 完成关闭后置位；后到的关闭入口在这里等待，等待使用自己的关闭预算。 */
    KEVENT CloseDoneEvent;
    volatile LONG State;
    /* Close entry that owns the current close: normal file cleanup or the
       watchdog. Kept for the debug close-fault snapshot. */
    ULONG CloseSource;
    /* Debug-only fault injection: close deliberately drops owner releases so
       the verification path is exercised. Never set in release builds. */
    BOOLEAN TestDropSlotRelease;
    PCTRL_TRANSPORT_RUNTIME TransportRuntime;
    PCTRL_ASYNC_SLOT_REQUEST PendingEventSlots[YUMEDISK_MAX_TARGETS];
    /* Filled immediately before a debug close-failure bugcheck; the bugcheck
       parameters carry this address so a dump can be decoded without guessing
       which session failed. Release builds never write it. */
    CTRL_CLOSE_FAULT CloseFault;
} CTRL_FILE_CONTEXT, *PCTRL_FILE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CTRL_DEVICE_CONTEXT, ControlGetContext);
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CTRL_FILE_CONTEXT, ControlGetFileContext);
