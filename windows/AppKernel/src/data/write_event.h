#pragma once

#include "disk/disk.h"

/*
 * 写事件在 staging 期间的记录。一笔系统 WRITE 的终态只由驱动的 closed 给出：
 * 宿主不再按自己看到的 seq 推断成败，closed 带着该事件的 Status 一起到达。
 *
 * 记录按 EventId 索引，只做两件事：
 * - 事件已失败时拒绝后续同 EventId 分片（不 stage，只回失败 ack）；
 * - 承载 staging 的提交/回滚：记录在 closed 之前既不能提交也不能丢弃。
 *
 * 隐式前提（协议保证）：分片被 ack 意味着该分片的 stage_write 已经返回，
 * 驱动只有在收到 ack 之后才会结算该分片，所以 closed 一定排在所有已发分片的
 * stage_write 之后；closed 到达时该事件的 staging 已经完整，可以整体提交或
 * 整体回滚。
 *
 * 驱动确认后调用一次 write_event_finished：Status 为 0 时宿主提交该事件的
 * staging，非 0 时丢弃/回滚整个 staging。找不到记录的 closed（事件从未 stage
 * 过或已经收口）只记协议错误，不再回调。移除/关闭直接释放记录，不逐事件
 * 回调；宿主靠 DeviceRemoved/close 清理 staging。
 */
BOOLEAN AkWriteEventBegin(
    _Inout_ AK_DISK* disk,
    _In_ const YUMEDISK_WRITE_SLOT_HEADER* header,
    _Out_ AK_STATUS* out_status);

void AkWriteEventEnd(
    _Inout_ AK_DISK* disk,
    _In_ const YUMEDISK_WRITE_SLOT_HEADER* header,
    _In_ AK_STATUS fragment_status);

/* 驱动确认一条写事件的终态：按 status 提交或回滚 staging，恰好回调
   write_event_finished 一次。status 为 0 或负 NTSTATUS。 */
void AkWriteEventClosed(
    _Inout_ AK_DISK* disk,
    _In_ UINT64 event_id,
    _In_ LONG status);

/* Removal/close: releases every record without a per-event callback. */
void AkWriteEventsFinishAll(
    _Inout_ AK_DISK* disk,
    _In_ AK_STATUS status);

void AkWriteEventsDestroy(
    _Inout_ AK_DISK* disk);
