#pragma once

#include "session/session.h"

DWORD WINAPI AkSessionEventThreadProc(
    LPVOID context);

void AkEventDispatch(
    AK_SESSION* session,
    const YUMEDISK_DISK_EVENT* event_record);

/* 盘级事件分发：Starting 期间按类缓存，发布后直接交付，建盘失败后丢弃。 */
void AkEventHandleForDisk(
    AK_SESSION* session,
    AK_DISK* disk,
    const YUMEDISK_DISK_EVENT* event_record);

/* 建盘发布：调用方持有 disk->PublishLock。标记发布完成，再按 StopRequest、
   DeviceRemoved 的顺序交付 Starting 期间缓存的记录。 */
void AkEventPublishLocked(
    AK_SESSION* session,
    AK_DISK* disk);

/* 建盘失败：调用方持有 disk->PublishLock。清空缓存并标记失败，之后到达的
   事件既不缓存也不交付。 */
void AkEventDiscardLocked(
    AK_DISK* disk);
