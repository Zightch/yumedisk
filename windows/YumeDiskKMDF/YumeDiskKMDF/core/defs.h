#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "drain.h"
#include "../../../shared/yumedisk_proto.h"

/* Lifecycle records waiting for the application: one entry per disk id, two
   kinds (StopRequest, DeviceRemoved) per entry. Four times the disk rows so
   successive generations of a reused handle fit without eviction.
   The row count is the wire limit from the shared protocol header: one fact,
   one definition. */
#define CONTROL_MAX_DISKS         YUMEDISK_MAX_DISKS
#define CONTROL_EVENT_PENDING_SIZE (CONTROL_MAX_DISKS * 4u)

typedef enum _CONTROL_SESSION_STATE {
    ControlSessionInvalid = 0,
    ControlSessionActive,
    ControlSessionBroken,
    ControlSessionClosing,
    ControlSessionClosed
} CONTROL_SESSION_STATE;

/* Phase advances in one direction: Starting -> Configuring -> Ready ->
   Removing -> Free. Starting means the child has
   not settled; Configuring means the unit is configured and the watch/event
   submissions are being installed, and the row is not yet visible to other
   transactions. The removal order is fixed in close-invariants.md §2.1. */
typedef enum _CONTROL_DISK_PHASE {
    ControlDiskFree = 0,
    ControlDiskStarting,
    ControlDiskConfiguring,
    ControlDiskReady,
    ControlDiskRemoving
} CONTROL_DISK_PHASE;

typedef enum _CONTROL_STOP_KIND {
    ControlStopNone = 0,
    ControlStopCold,
    ControlStopEject,
    ControlStopExternal     /* adapter stopped without a command from us */
} CONTROL_STOP_KIND;

typedef enum _CONTROL_SLOT_KIND {
    ControlSlotBatch = 0,
    ControlSlotEvent,
    ControlSlotWatch
} CONTROL_SLOT_KIND;

/* ------------------------------------------------------------------ */
/* Forward declarations                                                */
/* ------------------------------------------------------------------ */

typedef struct _CONTROL_DEVICE CONTROL_DEVICE, *PCONTROL_DEVICE;
typedef struct _CONTROL_SESSION CONTROL_SESSION, *PCONTROL_SESSION;
typedef struct _CONTROL_DISK CONTROL_DISK, *PCONTROL_DISK;
typedef struct _CONTROL_RUNTIME CONTROL_RUNTIME, *PCONTROL_RUNTIME;
typedef struct _CONTROL_SLOT CONTROL_SLOT, *PCONTROL_SLOT;

/* ------------------------------------------------------------------ */
/* Async slot owner                                                    */
/* ------------------------------------------------------------------ */

typedef struct _CONTROL_BATCH_CONTEXT {
    PCONTROL_SLOT Slot;
    YUMEDISK_CANCEL_SLOT Cancel;
} CONTROL_BATCH_CONTEXT, *PCONTROL_BATCH_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CONTROL_BATCH_CONTEXT, ControlGetBatchContext)

typedef enum _CONTROL_CANCEL_STATE {
    ControlCancelNone = 0,
    ControlCancelArmed,
    ControlCancelRunning
} CONTROL_CANCEL_STATE;

struct _CONTROL_SLOT {
    LIST_ENTRY Link;
    PCONTROL_RUNTIME Runtime;
    PCONTROL_DISK Disk;
    ULONG64 DiskGeneration;
    WDFREQUEST Request;
    ULONG64 Token; /* Runtime->Lock. Zero after the unique completion claim. */
    ULONG_PTR Information;
    CONTROL_SLOT_KIND Kind;
    CONTROL_CANCEL_STATE CancelState; /* Runtime->Lock; only batches arm cancellation. */
    NTSTATUS FinalStatus; /* Valid after the token is claimed. */
};

/* ------------------------------------------------------------------ */
/* Transport runtime (RuntimeLock)                                     */
/* ------------------------------------------------------------------ */

typedef struct _CONTROL_RUNTIME {
    /*
     * RuntimeLock: the slot free list and the runtime's own state only.
     * Never held across a miniport call, a completion or a copy.
     */
    KSPIN_LOCK Lock;

    LIST_ENTRY FreeSlots;

    /* Synchronous requests admitted under Session->Lock. Each disk drains
       its own async slots before its row can be released. */
    CONTROL_DRAIN InFlight;
    volatile LONG64 NextToken;
} CONTROL_RUNTIME;

/* ------------------------------------------------------------------ */
/* Session pending lifecycle records (one entry per disk id)           */
/* ------------------------------------------------------------------ */

typedef struct _CONTROL_EVENT_PENDING_ENTRY {
    BOOLEAN Used;
    ULONG DiskId;
    BOOLEAN StopRequest;
    BOOLEAN DeviceRemoved;
    YUMEDISK_DISK_EVENT StopRecord;
    YUMEDISK_DISK_EVENT RemovedRecord;
} CONTROL_EVENT_PENDING_ENTRY;

/* ------------------------------------------------------------------ */
/* Per-disk node                                                       */
/* ------------------------------------------------------------------ */

/* The start report publishes both fields together under Session->Lock. */
typedef struct _CONTROL_ENDPOINT {
    PYUMEDISK_CONTROL_SUBMIT_ROUTINE Submit;
    ULONG64 Context;
} CONTROL_ENDPOINT;

struct _CONTROL_DISK {
    /* Row lifetime. Initialized once before the session is published. */
    PCONTROL_SESSION Session;
    WDFWORKITEM FinalizeWorkItem;
    CONTROL_DRAIN SubmitRefs; /* calls inside the endpoint */
    CONTROL_DRAIN SlotRefs;   /* through WDF completion, including cancellation */
    KEVENT ChildGoneEvent;
    KEVENT StartEvent;
    KEVENT PrepareArriveEvent;

    /* Generation lifetime. A free row has no identity or outstanding owners. */
    ULONG Id;
    ULONG64 Generation;
    CONTROL_DISK_PHASE Phase;
    CONTROL_STOP_KIND StopKind;
    WCHAR FriendlyName[YUMEDISK_FRIENDLY_NAME_MAX_CHARS];

    WDFDEVICE ChildDevice;
    PDEVICE_OBJECT ChildPdo;
    BOOLEAN ChildListed; /* WDF still needs a missing report. */
    BOOLEAN ChildGone;
    NTSTATUS StartStatus;

    /* Child cleanup withdraws the endpoint. Only ControlMiniportClose drops
       the FDO reference, after all calls through the endpoint have returned. */
    PDEVICE_OBJECT MiniportDeviceObject;
    CONTROL_ENDPOINT Endpoint;

    BOOLEAN WatchPending;
    YUMEDISK_DISK_EVENT EventBuffer;
    ULONG64 EventSlotId; /* Zero when no event slot is armed. */

    /* PrepareReady may arrive before or after the create's decision. */
    WDFREQUEST PrepareRequest;
    NTSTATUS PrepareDecision;
};

/* ------------------------------------------------------------------ */
/* Session                                                             */
/* ------------------------------------------------------------------ */
struct _CONTROL_SESSION {
    /*
     * Lock: lifecycle state, the disk table, the session-wide event
     * submission and the event cache. Never held across a miniport call,
     * a PnP wait or a request completion.
     */
    KSPIN_LOCK Lock;

    CONTROL_SESSION_STATE State;
    ULONGLONG SessionId;
    WDFDEVICE Device;
    PFILE_OBJECT CleanupFile; /* Last-handle cleanup pin, released on Closed. */
    volatile LONG64 LastHeartbeat;

    WDFTIMER WatchdogTimer;
    WDFWORKITEM CloseWorkItem;
    KEVENT CloseDoneEvent;

    CONTROL_DISK Disks[CONTROL_MAX_DISKS];

    /* Application event slot: one outstanding per session. */
    WDFREQUEST EventRequest;
    PVOID EventVa;
    ULONG64 NextEventSlotId;

    CONTROL_EVENT_PENDING_ENTRY EventPending[CONTROL_EVENT_PENDING_SIZE];

    CONTROL_RUNTIME Runtime;

    /* Control-plane transactions in flight (create, remove, eject
       finalize). Close flips the state first and then waits for zero. */
    CONTROL_DRAIN ControlOps;

    /* Bus callbacks pin the session under the device lock until they leave. */
    CONTROL_DRAIN BusRefs;

    /* First failure seen by the close sweep; reported to the CLOSE caller. */
    NTSTATUS CloseFailure;
};

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CONTROL_SESSION, ControlGetSessionContext)

/* ------------------------------------------------------------------ */
/* Bus device                                                          */
/* ------------------------------------------------------------------ */

typedef enum _CONTROL_ADMISSION {
    ControlDeviceCreating,
    ControlDeviceIdle,
    ControlDeviceOpening,
    ControlDeviceActive,
    ControlDeviceClosing
} CONTROL_ADMISSION;

typedef struct _CONTROL_DEVICE {
    WDFDEVICE Device;
    WDFCHILDLIST ChildList;
    volatile LONG64 NextGeneration; /* PDO identities outlive a session. */

    KSPIN_LOCK Lock;
    PCONTROL_SESSION Session;

    /* Lock protects admission, the published session and PDO rundown.
       Hardware readiness is independent of a session surviving a restart. */
    CONTROL_ADMISSION Admission;
    BOOLEAN HardwareReady;
    BOOLEAN BusDetached;
    ULONG ChildCount;
    /* IoRegisterPlugPlayNotification(GUID_DEVINTERFACE_DISK) 句柄。 */
    PVOID DiskNotification;
} CONTROL_DEVICE, *PCONTROL_DEVICE;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CONTROL_DEVICE, ControlGetDeviceContext)
