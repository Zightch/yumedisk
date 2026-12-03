#pragma once

#include "..\..\core\defs.h"

/* Record a close-path invariant failure.
 *
 * Debug builds fill CTRL_FILE_CONTEXT.CloseFault and bugcheck with the
 * snapshot address in the parameters, so a kernel dump carries the stage,
 * reason and counters. Release builds never self-bugcheck: they block the
 * close thread forever, which is the documented hard-hang symptom of a close
 * bug. The function does not return. */
VOID
ControlCloseFaultRecord(
    _Inout_ PCTRL_FILE_CONTEXT FileContext,
    _In_ ULONG Reason,
    _In_ ULONG Stage,
    _In_ NTSTATUS LastStatus,
    _In_ LONG ActiveCount
);
