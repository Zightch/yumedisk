#pragma once

#include "common/internal.h"
#include "session/session_handle.h"

/* 公开的 AK_DISK* 只是句柄值的载体，禁止解引用。内部对象仍然是
   struct AK_DISK；句柄表把进程内单调递增的 64 位 id 映射到 entry，entry
   同时是会话盘链表的节点。

   生命周期：
   - AkDiskHandleCreate 分配 entry，Refs = 1 代表句柄表自身那一份引用。
   - AkDiskLookupPin 只在 bucket 锁内“找到且未 retire”后递增 Refs，之后
     调用方可以在不持 bucket 锁的情况下安全使用 entry/object。
   - AkDiskRetireEntry 在 bucket 独占锁内标记 Retired 并摘除，之后任何
     lookup 都不可能再拿到它；随后从会话链表摘除并归还句柄表引用。
   - 最后一个 unpin（或 retire 时已经没有 pin）负责释放对象内存和 entry，
     并归还 entry 持有的 session 引用。

   锁顺序：Session.LifecycleLock -> bucket -> Session.Lock -> Disk.Lock ->
   Disk.WriteTrackLock。bucket 锁只包住查表/增删，不在其内取任何其他锁。
   Session.PinLock 是叶子锁，只在归还/等待 session 引用时使用。 */

typedef UINT64 AK_DISK_ID;

typedef struct AK_DISK_ENTRY {
    AK_DISK_ID Id;
    struct AK_SESSION* Session;
    /* 盘 entry 存活期间持有的一份 session 引用；最后一个 unpin 释放盘 entry
       时才归还，保证 session 不会先于盘句柄/查询 pin 消失。 */
    struct AK_SESSION_ENTRY* SessionEntry;
    struct AK_DISK* Object;
    /* 句柄表自身 1 份 + 每次 lookup pin。 */
    volatile LONG Refs;
    /* retire 后 lookup 一律 NOT_FOUND；读写都用 Interlocked。 */
    volatile LONG Retired;
    struct AK_DISK_ENTRY* HashNext;
    struct AK_DISK_ENTRY* SessionNext;
} AK_DISK_ENTRY;

/* 分配 id、创建 entry（Refs = 1）并插入全局表，同时给 session entry 增加
   一份引用。entry 尚未进入会话链表，调用方随后用
   AkSessionRegisterDiskEntry 注册；插入表时调用方必须已经持有
   session->LifecycleLock 共享门。 */
AK_STATUS AkDiskHandleCreate(
    AK_SESSION_ENTRY* session_entry,
    AK_DISK* object,
    AK_DISK_ENTRY** out_entry);

/* 解码句柄并 pin。NULL -> INVALID_PARAMETER；未知/已 retire -> NOT_FOUND。 */
AK_STATUS AkDiskLookupPin(
    AK_DISK* handle,
    AK_DISK_ENTRY** out_entry);

/* 归还一次 pin；最后一次归还负责释放对象与 entry（对象内部资源必须已经由
   teardown 释放）。 */
VOID AkDiskUnpin(
    AK_DISK_ENTRY* entry);

/* 标记 retire、摘出句柄表和会话链表、归还句柄表引用。调用方必须持有
   session->LifecycleLock（共享或独占）。 */
VOID AkDiskRetireEntry(
    AK_DISK_ENTRY* entry);

BOOLEAN AkDiskEntryIsRetired(
    const AK_DISK_ENTRY* entry);

AK_DISK* AkDiskHandleFromEntry(
    const AK_DISK_ENTRY* entry);
