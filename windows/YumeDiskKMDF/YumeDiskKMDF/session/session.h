#pragma once

#include "..\core\defs.h"

NTSTATUS
ControlSessionTryOpen(
    _In_ WDFFILEOBJECT FileObject,
    _Out_opt_ UINT64* SessionId
);

VOID
ControlSessionCleanup(
    _In_ WDFFILEOBJECT FileObject
);

/* 唯一的关闭入口：watchdog 和 EvtFileCleanup 都从这里进入。 */
VOID
ControlSessionClose(
    _Inout_ PCTRL_FILE_CONTEXT FileContext
);

NTSTATUS
ControlSessionHeartbeat(
    _In_ WDFFILEOBJECT FileObject,
    _Out_opt_ UINT64* SessionId
);

NTSTATUS
ControlSessionAcquire(
    _In_ WDFFILEOBJECT FileObject,
    _Outptr_ PCTRL_FILE_CONTEXT* SessionContext,
    _Out_opt_ UINT64* SessionId
);

VOID
ControlSessionRelease(
    _In_ PCTRL_FILE_CONTEXT SessionContext
);

NTSTATUS
ControlSessionAcquireSlot(
    _In_ WDFFILEOBJECT FileObject,
    _Outptr_ PCTRL_FILE_CONTEXT* SessionContext,
    _Out_ UINT64* SessionId
);

VOID
ControlSessionReleaseSlot(
    _In_ PCTRL_FILE_CONTEXT SessionContext
);
