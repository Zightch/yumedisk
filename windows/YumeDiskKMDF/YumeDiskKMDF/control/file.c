/*++
    control/file.c - file object lifecycle.

    CreateFile opens the one control session; cleanup is one of the two close
    entries and runs the shared close path. No handle means no session: the
    open either succeeds completely or the create fails.
--*/

#include "../core/defs.h"
#include "../session/session.h"
#include "file.h"

VOID
ControlEvtFileCreate(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _In_ WDFFILEOBJECT FileObject)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    PCTRL_SESSION session;
    NTSTATUS status;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CTRL_SESSION);

    status = WdfObjectAllocateContext(FileObject, &attributes, &session);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    status = ControlSessionOpen(session, Device, FileObject);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    WdfRequestComplete(Request, STATUS_SUCCESS);
}

VOID
ControlEvtFileCleanup(
    _In_ WDFFILEOBJECT FileObject)
{
    PCTRL_SESSION session;

    session = ControlGetSessionContext(FileObject);
    if (session == NULL) {
        return;
    }

    ControlSessionClose(session);

    /*
     * Drain the watchdog callback before the file object (and therefore the
     * timer and the work item, which are its children) goes away. Both waits
     * are for objects this session created; the timer callback only enqueues,
     * the work item either lost the close election or already finished it.
     */
    if (session->WatchdogTimer != NULL) {
        WdfTimerStop(session->WatchdogTimer, TRUE);
    }
    if (session->CloseWorkItem != NULL) {
        WdfWorkItemFlush(session->CloseWorkItem);
    }
}

VOID
ControlEvtFileClose(
    _In_ WDFFILEOBJECT FileObject)
{
    PCTRL_SESSION session;

    session = ControlGetSessionContext(FileObject);
    if (session == NULL) {
        return;
    }

    /*
     * Close is only reached after cleanup, which has already completed the
     * session close and drained the timer and work item.
     */
}
