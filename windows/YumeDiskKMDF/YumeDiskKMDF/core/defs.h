#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "../../../shared/yumedisk_proto.h"

/* ------------------------------------------------------------------ */
/* Pool tags                                                           */
/* ------------------------------------------------------------------ */

#define CONTROL_TAG_MESSAGE 'SMYD'
#define CONTROL_TAG_SLOT    'LSYD'
#define CONTROL_TAG_POOL    'OPYD'
#define CONTROL_TAG_NAME    'NMYD'

/* ------------------------------------------------------------------ */
/* Fixed sizes and timeouts                                            */
/* ------------------------------------------------------------------ */

/*
 * IOCTL_SCSI_MINIPORT prefix (SRB_IO_CONTROL, the 28-byte header part) and
 * the message that follows it. Both sides of the driver pair use the same
 * shared description; keep the count out of a header that includes ntddscsi.h.
 */
#define CONTROL_IOCTL_HEADER_SIZE 28u

#define CONTROL_WATCHDOG_PERIOD_MS 10000u

/* KeQueryInterruptTime is in 100 ns units. */
#define CONTROL_HEARTBEAT_TIMEOUT_100NS (10ull * 1000ull * 1000ull * 10ull)

#define CONTROL_TARGET_NONE 0xFFFFFFFFu

/* ------------------------------------------------------------------ */
/* Session lifecycle                                                   */
/* ------------------------------------------------------------------ */

typedef enum _CTRL_SESSION_STATE {
    ControlSessionInvalid = 0,
    ControlSessionActive,
    ControlSessionClosing,
    ControlSessionClosed
} CTRL_SESSION_STATE;

/* ------------------------------------------------------------------ */
/* Per-target control-side state (state table, one lock per target)     */
/* ------------------------------------------------------------------ */

/*
 * The KMDF side only owns the friendly name registered ahead of a create.
 * Lifecycle, generation and the event channel belong to the miniport, never
 * here.
 */
typedef struct _CTRL_TARGET_STATE {
    KSPIN_LOCK Lock;
    BOOLEAN NamePending;
    WCHAR FriendlyName[YUMEDISK_FRIENDLY_NAME_MAX_CHARS];
} CTRL_TARGET_STATE;

typedef struct _CTRL_DEVICE {
    WDFDEVICE Device;
    PDRIVER_OBJECT DriverObject;
    PVOID NotificationEntry;
    CTRL_TARGET_STATE Targets[YUMEDISK_MAX_TARGETS];
} CTRL_DEVICE, *PCTRL_DEVICE;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CTRL_DEVICE, ControlGetDeviceContext)

typedef struct _CTRL_SESSION CTRL_SESSION, *PCTRL_SESSION;
typedef struct _CTRL_SLOT CTRL_SLOT, *PCTRL_SLOT;

/* ------------------------------------------------------------------ */
/* Async slot owner                                                    */
/* ------------------------------------------------------------------ */

struct _CTRL_SLOT {
    LIST_ENTRY Link;
    struct _CTRL_RUNTIME *Runtime;
    PCTRL_SESSION Session;
    WDFREQUEST Request;
    ULONG64 Token;
    ULONG_PTR Information;
    BOOLEAN EventSlot;
};

/* ------------------------------------------------------------------ */
/* Transport runtime (AdapterLock)                                     */
/* ------------------------------------------------------------------ */

typedef struct _CTRL_RUNTIME {
    /*
     * AdapterLock: the slot free list and the runtime's own state only.
     * Never held across a miniport call, a completion, or a copy.
     */
    KSPIN_LOCK Lock;

    /*
     * Unbounded slot set: completed slots are cached here for reuse, and a
     * new slot is allocated when the list is empty. No admission cap; the
     * close path still waits on InFlightRequests/PendingSlots/ActiveSlots.
     */
    LIST_ENTRY FreeSlots;

    /*
     * Counters are the fast path: atomic increments at admission and
     * atomic decrements on the completion that owns the admission. The
     * close path waits on the aggregate event these counters signal.
     */
    volatile LONG InFlightRequests;
    volatile LONG PendingSlots;
    volatile LONG ActiveSlots;

    KEVENT InFlightEvent;
    KEVENT SlotsEvent;
    KEVENT ActiveEvent;

    /*
     * Aggregate of the three counters: set by the decrement that leaves all
     * three at zero. The close path waits on this one event and rechecks the
     * counters; the per-counter events above stay as each counter's own
     * advance signal.
     */
    KEVENT DrainedEvent;

    volatile LONG64 NextToken;

    /* Miniport identity, set by ControlMiniportOpen, cleared by close. */
    PFILE_OBJECT MiniportFileObject;
    PDEVICE_OBJECT MiniportDeviceObject;
} CTRL_RUNTIME, *PCTRL_RUNTIME;

/* ------------------------------------------------------------------ */
/* Session                                                             */
/* ------------------------------------------------------------------ */

struct _CTRL_SESSION {
    /*
     * SessionLock: lifecycle state, SessionId, the endpoint generation and
     * the session-wide event submission. It is never nested with the
     * AdapterLock or a TargetLock.
     */
    KSPIN_LOCK Lock;

    /*
     * The event channel is session wide: at most one posted event slot
     * request is outstanding for the whole session. EventRequest is that
     * request, under Lock.
     */
    WDFREQUEST EventRequest;

    CTRL_SESSION_STATE State;
    ULONGLONG SessionId;
    volatile LONG64 LastHeartbeat;

    KEVENT CloseDoneEvent;

    WDFTIMER WatchdogTimer;
    WDFWORKITEM CloseWorkItem;
    WDFDEVICE Device;

    /* Endpoint handed to the miniport by AttachControl, under Lock. */
    ULONG64 SubmitRoutine;
    ULONG64 MiniportContext;
    BOOLEAN EndpointAttached;

    /*
     * Result of the last DetachControl this session sent, under Lock. A
     * failure means the miniport may still hold the endpoint; it is kept
     * across close so the DEVICE_BUSY the next AttachControl sees has a
     * recorded cause.
     */
    NTSTATUS DetachStatus;

    CTRL_RUNTIME Runtime;
};

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CTRL_SESSION, ControlGetSessionContext)

/* ------------------------------------------------------------------ */
/* GUIDs used by the control device                                    */
/* ------------------------------------------------------------------ */

/* {2accfe60-c130-11d2-b082-00a0c91efb8b} GUID_DEVINTERFACE_STORAGEPORT */
static const GUID CONTROL_GUID_STORAGEPORT = {
    0x2accfe60, 0xc130, 0x11d2, { 0xb0, 0x82, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b }
};

/* {53f56307-b6bf-11d0-94f2-00a0c91efb8b} GUID_DEVINTERFACE_DISK */
static const GUID CONTROL_GUID_DISK_INTERFACE = {
    0x53f56307, 0xb6bf, 0x11d0, { 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b }
};

/* {cb3a4004-46f0-11d0-b08f-00609713053f} GUID_DEVICE_INTERFACE_ARRIVAL */
static const GUID CONTROL_GUID_INTERFACE_ARRIVAL = {
    0xcb3a4004, 0x46f0, 0x11d0, { 0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f }
};
