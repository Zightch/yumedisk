#pragma once

#include "common/internal.h"

/* 公开的 AK_SESSION* 与 AK_DISK* 一样，只是句柄值的载体，禁止解引用。
   全局 256 桶句柄表把进程内单调递增的 64 位 session id 映射到 entry；entry
   的 Refs 由三部分组成：

   - 句柄表自身的 1 份；
   - 每次 AkSessionLookupPin 的 pin；
   - 每个 AkDiskCreate 成功建出的盘 entry 持有的 1 份（盘 entry 在最后一个
     pin 归还、被释放时才归还这份引用）。

   因此只要还有盘句柄（或盘查询 pin）存在，session 对象就不会被释放。
   AkClose 在独占 LifecycleLock 内 sweep 并 retire 会话 entry，然后在门外等
   Refs 降到 1（只剩 close 自己），再销毁资源并释放 session。

   编码用低两位与 AK_DISK 区分：session = 10，disk = 01。把一种句柄误传给
   另一种 API 会解码失败并返回 NOT_FOUND，而不是撞上同号对象。 */

typedef UINT64 AK_SESSION_ID;

typedef struct AK_SESSION_ENTRY {
    AK_SESSION_ID Id;
    struct AK_SESSION* Object;
    /* 句柄表自身 1 份 + session pin + 盘 entry 引用。 */
    volatile LONG Refs;
    /* retire 后 lookup 一律 NOT_FOUND。 */
    volatile LONG Retired;
    struct AK_SESSION_ENTRY* HashNext;
} AK_SESSION_ENTRY;

/* 分配 id、创建 entry（Refs = 1）并插入全局表。会话尚未对宿主发布，但
   调用方可以在返回后立即用 AkSessionAddRef 给盘 entry 持一份引用。 */
AK_STATUS AkSessionHandleCreate(
    AK_SESSION* object,
    AK_SESSION_ENTRY** out_entry);

/* 解码句柄并 pin。NULL -> INVALID_PARAMETER；未知/已 retire -> NOT_FOUND。 */
AK_STATUS AkSessionLookupPin(
    AK_SESSION* handle,
    AK_SESSION_ENTRY** out_entry);

/* 盘 entry 在创建时对 session 持一份引用；必须与 AkSessionReleaseEntry 配对。 */
VOID AkSessionAddRef(
    AK_SESSION_ENTRY* entry);

/* 归还一次 pin/引用。会话 entry 的最终释放由 AkClose 负责（它自己持有最后
   一份引用），因此这里只递减并唤醒等待者。 */
VOID AkSessionReleaseEntry(
    AK_SESSION_ENTRY* entry);

/* 标记 retire、摘出句柄表、归还句柄表引用。调用方必须持有会话
   LifecycleLock 独占门，并保留自己的 pin 供随后的等待/释放。 */
VOID AkSessionRetireEntry(
    AK_SESSION_ENTRY* entry);

/* AkClose 在释放独占门之后调用：等待所有外部 pin/盘 entry 引用归还，
   即 Refs 降到 1（只剩 close 自己）。没有超时，沿用停机“不返回”策略。 */
VOID AkSessionWaitForFinalRef(
    AK_SESSION_ENTRY* entry);

AK_SESSION* AkSessionHandleFromEntry(
    const AK_SESSION_ENTRY* entry);
