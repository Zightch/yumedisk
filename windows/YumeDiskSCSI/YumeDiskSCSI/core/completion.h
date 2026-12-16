#pragma once

#include <ntddk.h>
#include "../../../shared/yumedisk_proto.h"

/* The endpoint validates Routine before handing a submission to a queue.
   An empty completion denotes an unarmed watch or event slot. */
typedef struct _YD_COMPLETION {
    PYUMEDISK_CONTROL_COMPLETE_ROUTINE Routine;
    UINT64 Context;
    UINT64 Token;
} YD_COMPLETION;

/* Take the callback under the owner's lock, invoke it after unlocking. */
static __inline YD_COMPLETION YdTakeCompletion(_Inout_ YD_COMPLETION *Owner)
{
    YD_COMPLETION completion = *Owner;
    RtlZeroMemory(Owner, sizeof(*Owner));
    return completion;
}

static __inline VOID YdComplete(_In_ YD_COMPLETION Completion, _In_ NTSTATUS Status)
{
    if (Completion.Routine != NULL) {
        Completion.Routine(Completion.Context, Completion.Token, Status);
    }
}
