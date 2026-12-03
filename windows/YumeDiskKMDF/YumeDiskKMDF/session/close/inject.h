#pragma once

#include "..\..\core\defs.h"

#if DBG
/* Debug-only fault injection. Reads TestCloseTimeoutMs from
   HKLM\SYSTEM\CurrentControlSet\Services\YumeDiskKMDF\Parameters and overrides
   the cleanup-stage timeout for this close. Value 0 means "poll once", which
   forces the timeout path on a healthy close; the value is clamped to
   0..60000. Returns FALSE when the value is absent or the registry query
   fails. */
BOOLEAN
ControlCloseTestOverrideTimeout(
    _Out_ ULONG* TimeoutMs
);

/* Debug-only fault injection: when TestDropSlotRelease is a non-zero DWORD
   under the same Parameters key, the close path skips the owner release, so
   PendingSlotCount never reaches zero and the close verification must catch
   it. Returns FALSE when the value is absent. */
BOOLEAN
ControlCloseTestDropSlotRelease(
    VOID
);
#endif
