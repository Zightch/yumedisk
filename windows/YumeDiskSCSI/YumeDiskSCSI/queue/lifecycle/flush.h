#pragma once

#include "../../core/defs.h"

NTSTATUS YdFlushStart(_Inout_ YD_ADAPTER *Adapter);
VOID YdFlushStop(_Inout_ YD_ADAPTER *Adapter);
NTSTATUS YdFlushSubmit(_Inout_ YD_UNIT *Unit, _Inout_ PSTORAGE_REQUEST_BLOCK Srb);
VOID YdFlushEnqueueLocked(_Inout_ YD_UNIT *Unit, _Inout_ YD_FLUSH_JOB *Job);

VOID YdFlushWaitIdle(_Inout_ YD_UNIT *Unit);
