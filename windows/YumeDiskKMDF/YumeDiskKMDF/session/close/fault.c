#include "fault.h"

VOID
ControlCloseFaultRecord(
    _Inout_ PCTRL_FILE_CONTEXT FileContext,
    _In_ ULONG Reason,
    _In_ ULONG Stage,
    _In_ NTSTATUS LastStatus,
    _In_ LONG ActiveCount
)
{
#if DBG
    PCTRL_CLOSE_FAULT fault;
    LARGE_INTEGER tick;

    fault = &FileContext->CloseFault;
    KeQuerySystemTimePrecise(&tick);
    fault->Signature = CTRL_CLOSE_FAULT_SIGNATURE;
    fault->Version = 1;
    fault->Reason = Reason;
    fault->Stage = Stage;
    fault->Source = FileContext->CloseSource;
    fault->TargetId = MAXULONG;
    fault->SessionId = FileContext->SessionId;
    fault->PendingSlotCount =
        InterlockedCompareExchange(&FileContext->PendingSlotCount, 0, 0);
    fault->InFlightRequestCount =
        InterlockedCompareExchange(&FileContext->InFlightRequestCount, 0, 0);
    fault->ActiveCount = ActiveCount;
    fault->LastStatus = LastStatus;
    fault->Tick = tick.QuadPart;
    KeMemoryBarrier();

    DbgPrintEx(
        DPFLTR_IHVDRIVER_ID,
        DPFLTR_ERROR_LEVEL,
        "YumeDiskKMDF: close fault reason=%lu stage=%lu source=%lu "
        "pendingSlot=%ld inFlight=%ld active=%ld status=0x%08lX\n",
        Reason,
        Stage,
        fault->Source,
        fault->PendingSlotCount,
        fault->InFlightRequestCount,
        fault->ActiveCount,
        (ULONG)LastStatus);

    /* 0xE2 is MANUALLY_INITIATED_CRASH. Parameter 1 identifies this driver's
       close invariant, 2/3 are the reason and stage, 4 points at the snapshot
       that carries the counters. */
    KeBugCheckEx(
        CTRL_CLOSE_BUGCHECK_CODE,
        (ULONG_PTR)CTRL_CLOSE_FAULT_SIGNATURE,
        (ULONG_PTR)Reason,
        (ULONG_PTR)Stage,
        (ULONG_PTR)fault);
#else
    /* A production build must not crash on an internal invariant. If the
       close path reaches this point it has already failed to settle owners;
       blocking the closing thread keeps the buffers valid and makes the bug
       visible as the documented hard hang instead of a silent leak. */
    DbgPrintEx(
        DPFLTR_IHVDRIVER_ID,
        DPFLTR_ERROR_LEVEL,
        "YumeDiskKMDF: close stuck reason=%lu stage=%lu source=%lu "
        "pendingSlot=%ld inFlight=%ld active=%ld status=0x%08lX\n",
        Reason,
        Stage,
        FileContext->CloseSource,
        InterlockedCompareExchange(&FileContext->PendingSlotCount, 0, 0),
        InterlockedCompareExchange(&FileContext->InFlightRequestCount, 0, 0),
        ActiveCount,
        (ULONG)LastStatus);

    {
        KEVENT neverSignalled;

        KeInitializeEvent(&neverSignalled, NotificationEvent, FALSE);
        KeWaitForSingleObject(
            &neverSignalled,
            Executive,
            KernelMode,
            FALSE,
            NULL);
    }
#endif
}
