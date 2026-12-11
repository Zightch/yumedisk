#pragma once

#include "session/session.h"

DWORD WINAPI AkSessionEventThreadProc(
    LPVOID context);

void AkEventDispatch(
    AK_SESSION* session,
    const YUMEDISK_DISK_EVENT* event_record);
