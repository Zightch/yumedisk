#pragma once

#include <ntddk.h>

/* Admission and the zero transition share the owner's lock. A waiter that
   observes zero must also know the last releaser has finished signaling. */
typedef struct _CONTROL_DRAIN {
    PKSPIN_LOCK Lock;
    ULONG Count;
    KEVENT Done;
} CONTROL_DRAIN;

static inline VOID
ControlDrainInitialize(_Out_ CONTROL_DRAIN *Drain, _In_ PKSPIN_LOCK Lock)
{
    Drain->Lock = Lock;
    Drain->Count = 0;
    KeInitializeEvent(&Drain->Done, NotificationEvent, FALSE);
}

/* Caller holds Drain->Lock and has checked admission. */
static inline VOID
ControlDrainAcquireLocked(_Inout_ CONTROL_DRAIN *Drain)
{
    ++Drain->Count;
}

static inline VOID
ControlDrainReleaseLocked(_Inout_ CONTROL_DRAIN *Drain)
{
    NT_ASSERT(Drain->Count != 0);
    if (--Drain->Count == 0) {
        KeSetEvent(&Drain->Done, IO_NO_INCREMENT, FALSE);
    }
}

static inline VOID
ControlDrainRelease(_Inout_ CONTROL_DRAIN *Drain)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(Drain->Lock, &oldIrql);
    ControlDrainReleaseLocked(Drain);
    KeReleaseSpinLock(Drain->Lock, oldIrql);
}

/* Close admission before waiting. Never block while holding the lock. */
_IRQL_requires_(PASSIVE_LEVEL)
static inline VOID
ControlDrainWait(_Inout_ CONTROL_DRAIN *Drain)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(Drain->Lock, &oldIrql);
    while (Drain->Count != 0) {
        KeClearEvent(&Drain->Done);
        KeReleaseSpinLock(Drain->Lock, oldIrql);
        KeWaitForSingleObject(&Drain->Done, Executive, KernelMode, FALSE, NULL);
        KeAcquireSpinLock(Drain->Lock, &oldIrql);
    }
    KeReleaseSpinLock(Drain->Lock, oldIrql);
}
