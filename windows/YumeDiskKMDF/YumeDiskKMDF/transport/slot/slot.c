/*++
    transport/slot/slot.c - direct endpoint submission and completion.

    The submit routine returns STATUS_PENDING when it kept the token and will
    call the completion routine exactly once; every other value means the
    command was settled inside the call and this function completes the
    request itself. A completion can run before the submit returns, so the
    submitter never touches the slot object after the call.
--*/

#include "../../core/defs.h"
#include "../../device/device.h"
#include "../../session/session.h"
#include "../miniport/miniport.h"
#include "../runtime.h"
#include "../../control/ioctl.h"
#include "slot.h"

VOID
ControlSlotComplete(
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ LONG Status)
{
    PCTRL_SLOT slot;
    PCTRL_SESSION session;
    PCTRL_RUNTIME runtime;
    WDFREQUEST request;
    ULONG_PTR information;
    ULONG targetId;
    BOOLEAN eventSlot;
    NTSTATUS status;

    slot = (PCTRL_SLOT)(ULONG_PTR)CompletionContext;
    if ((slot == NULL) || (slot->Token != Token)) {
        return;
    }

    session = slot->Session;
    if (session == NULL) {
        return;
    }

    runtime = slot->Runtime;
    request = slot->Request;
    information = slot->Information;
    targetId = slot->TargetId;
    eventSlot = slot->EventSlot;
    status = (NTSTATUS)Status;

    if (eventSlot) {
        ControlTargetReleaseEventSlot(ControlGetDeviceContext(session->Device),
                                      targetId,
                                      request);
    }

    if (request != NULL) {
        if (status == STATUS_SUCCESS) {
            WdfRequestCompleteWithInformation(request, status, information);
        } else {
            WdfRequestComplete(request, status);
        }
    }

    ControlSlotReturn(runtime, slot);
    ControlRuntimeReleaseSlot(runtime);
}

NTSTATUS
ControlSlotSubmit(
    _In_ PCTRL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PVOID MessageBuffer,
    _In_ ULONG MessageSize,
    _In_ ULONG TargetId,
    _In_ BOOLEAN EventSlot,
    _In_ ULONG_PTR Information)
{
    PCTRL_DEVICE device;
    PCTRL_RUNTIME runtime;
    PCTRL_SLOT slot;
    ULONG64 submitRoutine = 0;
    ULONG64 miniportContext = 0;
    LONG result;
    NTSTATUS status;

    device = ControlGetDeviceContext(Session->Device);
    runtime = &Session->Runtime;

    if (EventSlot) {
        if (!ControlTargetReserveEventSlot(device, TargetId, Request)) {
            WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
            return STATUS_DEVICE_BUSY;
        }
    }

    status = ControlRuntimeAdmitSlot(Session);
    if (!NT_SUCCESS(status)) {
        CtlTrace("S:admit", status, EventSlot);
        if (EventSlot) {
            ControlTargetReleaseEventSlot(device, TargetId, Request);
        }
        WdfRequestComplete(Request, status);
        return status;
    }

    if (!ControlMiniportGetEndpoint(Session, &submitRoutine, &miniportContext)) {
        CtlTrace("S:noep", 0, EventSlot);
        ControlRuntimeReleaseSlot(runtime);
        if (EventSlot) {
            ControlTargetReleaseEventSlot(device, TargetId, Request);
        }
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return STATUS_DEVICE_NOT_READY;
    }

    slot = ControlSlotAcquire(runtime);
    if (slot == NULL) {
        CtlTrace("S:noslot", 0, EventSlot);
        ControlRuntimeReleaseSlot(runtime);
        if (EventSlot) {
            ControlTargetReleaseEventSlot(device, TargetId, Request);
        }
        WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
        return STATUS_DEVICE_BUSY;
    }

    CtlTrace("S:submit", MessageSize, EventSlot);

    slot->Session = Session;
    slot->Request = Request;
    slot->Information = Information;
    slot->TargetId = TargetId;
    slot->EventSlot = EventSlot;

    result = ((PYUMEDISK_CONTROL_SUBMIT_ROUTINE)(ULONG_PTR)submitRoutine)(
        miniportContext,
        (UINT64)(ULONG_PTR)slot,
        (PYUMEDISK_MESSAGE)MessageBuffer,
        MessageSize,
        slot->Token);

    if (result != STATUS_PENDING) {
        /* Settled inline: the miniport will not call back for this token. */
        if (EventSlot) {
            ControlTargetReleaseEventSlot(device, TargetId, Request);
        }
        if ((NTSTATUS)result == STATUS_SUCCESS) {
            WdfRequestCompleteWithInformation(Request,
                                              (NTSTATUS)result,
                                              Information);
        } else {
            WdfRequestComplete(Request, (NTSTATUS)result);
        }
        ControlSlotReturn(runtime, slot);
        ControlRuntimeReleaseSlot(runtime);
    }

    return (NTSTATUS)result;
}
