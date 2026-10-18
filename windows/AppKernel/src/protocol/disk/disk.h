#pragma once

#include "common/ak_internal.h"

AK_STATUS AkProtocolCreateDisk(
    HANDLE file,
    UINT64 session_id,
    const AK_DISK_PARAMS* params);

AK_STATUS AkProtocolRemoveDisk(
    HANDLE file,
    UINT64 session_id,
    UINT32 target_id,
    ULONG flags);

AK_STATUS AkProtocolNotifyDataChanged(
    HANDLE file,
    UINT64 session_id,
    UINT32 target_id);

AK_STATUS AkProtocolQueryDebugState(
    HANDLE file,
    UINT64 session_id,
    YUMEDISK_DEBUG_STATE* out_debug_state);

AK_STATUS AkProtocolCancelSlot(
    HANDLE file,
    UINT64 session_id,
    UINT32 target_id,
    UINT32 slot_type,
    UINT64 slot_id);

AK_STATUS AkProtocolUnavailable(void);
