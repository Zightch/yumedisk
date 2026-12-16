#pragma once

#include "session/session.h"

DWORD WINAPI AkSessionEventThreadProc(
    LPVOID context);

/* 事件线程和建盘发布方通过 PublishLock 交接 Starting 期间的事件。 */
void AkEventDispatch(AK_SESSION* session, const YUMEDISK_DISK_EVENT* event_record);
void AkEventDeliverPendingLocked(AK_DISK* disk);
