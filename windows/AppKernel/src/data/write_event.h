#pragma once

#include "disk/disk.h"

/* Begin 成功后必须配对一次 End。首个本地错误阻止后续分片进入 staging。
   驱动可以提前交付失败终态，最后一个引用负责在锁外调用 write_event_finished。 */
AK_STATUS AkWriteEventBegin(AK_DISK* disk, UINT64 event_id, AK_WRITE_EVENT** out_event);
void AkWriteEventEnd(AK_DISK* disk, AK_WRITE_EVENT* event, AK_STATUS status);
void AkWriteEventReject(AK_DISK* disk, UINT64 event_id, AK_STATUS status);
void AkWriteEventClosed(AK_DISK* disk, UINT64 event_id, AK_STATUS status);

/* 拆除时 worker 已退出，宿主随盘清理尚未收到终态的 staging。 */
void AkWriteEventsDiscard(AK_DISK* disk);
