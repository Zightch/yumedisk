#pragma once

#include "../../core/defs.h"

/*
 * Slot commands (SubmitEventSlot / ReadBatch / WriteBatch) travel through the
 * attached endpoint. Returns STATUS_PENDING when the miniport kept the token
 * and will call the completion routine exactly once; any other value means
 * the command has already been settled and the request has been completed by
 * this call (the caller must not touch the request again). EventSlot marks
 * the session-wide event channel; ReadBatch and WriteBatch pass FALSE.
 */
NTSTATUS
ControlSlotSubmit(
    _In_ PCTRL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PVOID MessageBuffer,
    _In_ ULONG MessageSize,
    _In_ BOOLEAN EventSlot,
    _In_ ULONG_PTR Information);

/* Device-wide completion routine handed to the miniport by AttachControl. */
VOID
ControlSlotComplete(
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ LONG Status);
