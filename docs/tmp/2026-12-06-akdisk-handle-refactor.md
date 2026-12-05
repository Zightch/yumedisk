# AK_DISK 句柄/引用计数重构审计（decision B）

- 日期：2026-12-06
- 范围：`windows/AppKernel`（`include/appkernel.h`、`src/**`）、`windows/BackendRust/src/appkernel.rs` 与持有/使用盘句柄的 runtime 代码、定义 `AK_DISK` 契约的文档（`AppKernel-SDK文档.md`、`docs/protocols/driver-app/**`）
- 方法：只读审计，未修改任何源码，未运行测试，未提交。
- 目标：把所有 `AK_DISK*` 的存储、返回、传递、解引用、释放点，以及隐含的生命周期假设列全，供“句柄表 + 引用计数 + retire”重构逐点落地。
- 命名说明：标题里的 **decision B** 指“采用句柄/引用计数重构”这一决策；§3.1 里的 **A / B** 是两种对象模型候选，推荐 A，不要与 decision B 混淆。

---

## 0. 结论摘要

1. 当前 `AK_DISK*` 是**对象堆指针**，不是可校验句柄。所有“句柄失效后返回 NOT_FOUND / BUSY”的承诺（`AppKernel-SDK文档.md:635-647`、`include/appkernel.h:372-376`）都建立在一个无法兑现的前提上：调用方永远不会再用旧指针。AppKernel 内部没有任何机制在解引用前验证指针仍然有效。
2. 四个阻断项全部成立：
   - **B1 查询后释放（query-after-free）**：`AkQueryDiskState/Stats/WaitState` 对裸 `AK_DISK*` 直接取锁/读字段；`AkQueryDiskWaitState` 自身还先放锁再读原子字段。BackendRust 诊断路径在 handle 已释放、尚未清零的窗口里必然踩中。
   - **B2 第二次 remove 在 `TeardownLock` 上等待后触碰已释放盘**：`AkDiskRemove` 在拿锁前先读 `disk->Session`，拿锁后又取 `disk->Lock`；第一次拆除释放对象并释放锁后，第二次调用正好踩在释放后的内存上。`Removing -> DEVICE_BUSY` 的检查发生在已释放的锁上，逻辑上不可达。
   - **B3 create/register 与 sweep 竞态**：`AkDiskCreate` 在完成 worker/协议/`out_disk` 之前就把盘挂进 session 链表；`AkSessionRemoveAllDisks` / `AkSessionDestroy` / `AkClose` 不与该 create 串行，可以释放一个仍被 create 使用的对象。
   - **B6 BackendRust 在 create_gate 之前读 session**：旧实现先取 `session` 再加 `create_gate`；close 关闭并释放旧 session、open 安装新 session 后，create 仍拿旧指针进 `AkCreateDisk`。当前工作区已经改成“门内读 session”（`disks.rs:232-244`），并有回归测试（`tests.rs:307-361`），但契约仍需固化。
3. 推荐 **方案 A：全局（或会话分组）不透明句柄表 + 引用计数/pin + retire**，`AK_DISK*` 的值改为进程内单调递增的 64 位 id 编码，不再是可解引用指针。所有公开 API 先 lookup+pin，再操作；retire 后新 lookup 返回 `AK_STATUS_NOT_FOUND`，旧 pin 完成后才释放对象。AppKernel 同时增加 session 级 `LifecycleLock`：create/remove 持共享，`AkRemoveAllDisks` / `AkClose` 持独占，彻底线性化 B3。
4. 方案 B（指针 + 公开 `AkDiskPin/Unpin`）不选：它把 pin 责任推给所有宿主和历史调用点，却无法让 `AkDiskPin(旧指针)` 本身安全；要安全仍然需要一张表，等于 A 再加一套容易漏掉的公开协议。
5. 剩余需要人决策的点集中在：全局表还是会话表、`AK_SESSION` 是否也句柄化（决定 close 与并发调用的安全性）、32 位支持、`AkRemoveDisk` 是否严格等到最后一个 pin 归还才返回、版本号。

---

## 1. 穷举清单

### 1.1 AppKernel 对象、存储与内部约定

| # | file:line | 符号 | 对 `AK_DISK*` 做什么 | 生命周期/所有权假设 | 当前锁 | 风险 |
|---|---|---|---|---|---|---|
| A1 | `windows/AppKernel/src/common/internal.h:64-134` | `struct AK_DISK` | 定义盘对象：`Session`、`DiskCtx`、`DiskOps`、`State/Stats`、`Lock`、worker 数组、等待探针、`RegisteredInSession`、`SessionNext` | 对象从 `AkDiskCreate` 分配，到 `AkDiskDestroy` 释放；所有入口默认指针有效 | `disk->Lock`、`WriteTrackLock`；`RegisteredInSession/SessionNext` 名义上受 `session->Lock` | 公开裸指针；字段由不同锁保护；`RegisteredInSession` 有无锁读写 |
| A2 | `internal.h:43-62` | `struct AK_SESSION` | 持有 `DiskListHead`、`State.DiskCount`、`TeardownLock` | session 拥有链表；`TeardownLock` 串行拆除 | `Lock`、`TeardownLock` | create 完全不参与 `TeardownLock`，链表可被 create 并发改 |
| A3 | `internal.h:34-39` | `AK_DISK_WORKER_CONTEXT.Disk` | worker 线程持有盘对象裸指针 | worker 存活期内对象必须存活；`AkDiskStopWorkers` join 后才释放 | 无（靠 join） | 若 sweep 绕过 join 释放对象则 worker UAF（B3） |
| A4 | `internal.h:132` | `RegisteredInSession` | 标记盘是否挂在 session 链表 | 注册=TRUE、注销=FALSE；`AkDiskDestroy` 据此决定是否注销 | 写：`session->Lock`；读：`disk->Lock`（`lifecycle.c:481`）或无锁（`lifecycle.c:34`） | 跨锁数据竞争；读到 TRUE 后对象可能已被释放 |
| A5 | `internal.h:133` | `SessionNext` | 会话盘链表 next | 链表节点在注册期内稳定 | 名义 `session->Lock` | `AkDiskDestroy` 注销时在 session 锁内改；sweep 遍历时若 create 并发插入/删除会丢节点 |
| A6 | `internal.h:59` | `session->DiskListHead` | 会话盘链表头 | session 销毁时逐盘释放，最后置 NULL | `session->Lock`（注册/注销/查询）；sweep 只在 `TeardownLock` | create 与 sweep 并发修改，B3 |
| A7 | `internal.h:60-61` | `NextDiskRuntimeId` / `NextTxId` | 分配 runtime id / tx id | 与盘指针无关 | `session->Lock` | 无直接 UAF |
| A8 | `windows/AppKernel/src/disk/disk.h:5-41` | `AkDiskCreate/Remove/Notify/Report/Query*/DestroyDetached` 原型 | 内部 API 全部以裸 `AK_DISK*` 传递 | 调用方保证指针有效 | — | 同上；没有任何 lookup/校验入口 |

### 1.2 公开 API 与 ABI 暴露

| # | file:line | 符号 | 对 `AK_DISK*` 做什么 | 生命周期/所有权假设 | 当前锁 | 风险 |
|---|---|---|---|---|---|---|
| B1 | `windows/AppKernel/include/appkernel.h:21` | `typedef struct AK_DISK AK_DISK;` | opaque 句柄 | 宿主不得解引用 | — | 当前实现实际是堆对象指针；语义靠文档 |
| B2 | `appkernel.h:342-347` | `AkCreateDisk(..., AK_DISK** out_disk)` | 返回新盘指针 | 成功后宿主拥有句柄，直到 `AkRemoveDisk` | 内部无会话级 create 锁 | 与 sweep 竞态（B3）；失败路径内部已释放，`out_disk` 置 NULL |
| B3 | `appkernel.h:349-350` | `AkRemoveDisk(AK_DISK*)` | 拆除并释放对象 | 成功返回即对象已释放；重复调用应得 BUSY | 内部 `TeardownLock` + `disk->Lock` | 重复/并发 remove UAF（B2）；close 并发释放 session 后拿锁 UAF |
| B4 | `appkernel.h:352-353` | `AkNotifyDiskDataChanged(AK_DISK*)` | 取盘 session/target，发控制命令 | 调用时盘必须 Running 且已注册 | 先 `disk->Lock` 共享，后 `session->Lock` 共享 | 若对象在两步之间释放则 UAF；会话关闭后 `session` 可能也失效 |
| B5 | `appkernel.h:357-362` | `AkReportStagingAdopted(AK_DISK*)` | 回送 StopPending ack | 失败时 `disk` 仍有效 | 同 B4 | 同 B4 |
| B6 | `appkernel.h:364-366` | `AkQueryDiskState(AK_DISK*)` | 拷贝 `disk->State` | 调用方保证对象存活 | `disk->Lock` 共享 | 取锁前对象可能已释放：B1 |
| B7 | `appkernel.h:368-370` | `AkQueryDiskStats(AK_DISK*)` | 拷贝 `disk->Stats` | 同上 | `disk->Lock` 共享 | B1 |
| B8 | `appkernel.h:372-379` | `AkQueryDiskWaitState(AK_DISK*)` | 非阻塞快照等待阶段 | 文档明说“只对仍注册句柄调用，本函数不保活” | `TryAcquireSRWLockShared(&disk->Lock)` 后立即释放 | B1；且自身在放锁后继续读原子字段 |
| B9 | `windows/AppKernel/src/appkernel.c:113-169` | 所有 `Ak*` 导出包装 | 原样转发裸指针 | 同上 | 无 | 包装层没有校验机会 |
| B10 | `windows/AppKernel/AppKernel-SDK文档.md:86` | opaque handle 声明 | 对外承诺 `AK_DISK*` 不透明 | 宿主不得解引用/比较大小 | — | 与实现“可解引用对象指针”不一致 |
| B11 | `AppKernel-SDK文档.md:289-300` | `AkClose` 契约 | 返回即所有 `AK_DISK` 已释放；不得与 `AkRemoveDisk` 并发 | 调用方负责不并发 | 文档约束 | 实现只能在调用方守约时正确 |
| B12 | `AppKernel-SDK文档.md:613-647` | `AkRemoveDisk` 契约 | 置 Removing、重试到确定、释放对象、BUSY 语义 | 成功返回后旧指针失效 | `TeardownLock` | BUSY 检查不可安全实现（B2）；“对象已释放”与“可安全重复调用”矛盾 |
| B13 | `AppKernel-SDK文档.md:649-702` | Report / Notify 契约 | 失败时盘仍有效；必须 Running/已注册 | 调用方保证不并发 remove | — | 无运行时保活 |
| B14 | `AppKernel-SDK文档.md:703-778` | QueryState/Stats 契约 | 只读快照 | 调用方保证有效 | — | 未定义失效后的返回 |
| B15 | `AppKernel-SDK文档.md:780-862` | QueryWaitState 契约 | 非阻塞、try-lock、未注册返回 NOT_FOUND | 明说“不保活” | — | 文档把 UAF 责任完全下放给宿主 |
| B16 | `AppKernel-SDK文档.md:864-960` | `AK_DISK_OPS` / `disk_ctx` | 回调携带宿主 `disk_ctx` | `disk_ctx` 在 `AkRemoveDisk`/`AkClose` 返回前有效 | 回调闸门 | 与句柄生命周期是两套东西，重构不能把二者合并 |
| B17 | `windows/AppKernel/AppKernel设计文档.md:117-125` | 句柄模型 | 只暴露 `AK_SESSION*`/`AK_DISK*` | 宿主只能通过 C ABI 使用 | — | 未定义失效检测 |
| B18 | `AppKernel设计文档.md:199-210` | 删盘顺序 | 置 Removing → 停投递 → REMOVE_DISK → 收 slot → join → 事件 → 销毁 | target 已消失时仍走此路径 | — | 与实现一致；无并发 create 说明 |
| B19 | `AppKernel设计文档.md:300-323` | 线程/并发规则 | `disk_ctx` 必须在 remove/close 返回前有效；返回后无后台线程访问 | 宿主保证 | — | 没有句柄保活规则 |
| B20 | `docs/protocols/driver-app/close-invariants.md:12-17` | App 侧关闭约定 | 单盘删除、RemoveAll、会话销毁共用一把拆卸锁；调用方不得并发 `AkClose` 与 `AkRemoveDisk` | 调用方守约 | — | 恰好承认了锁无法保护“新到达的调用” |
| B21 | `docs/protocols/driver-app/close-invariants.md:48` | `I5` | 内核 sweep 按 target 实例快照；并发 CreateDisk 复用后旧 sweep 跳过 | 仅描述内核层 | — | AppKernel 用户态层没有对应的实例/代际检查 |
| B22 | `windows/BackendRust/BackendRust-SDK文档.md:237,283-307,356-378` | BackendRust 对外说明 | `handle`/`AK_DISK*` 的有效性、`RemoveError`、notify 前置条件 | runtime 表内 handle 有效 | — | “有效”只由 BackendRust 自己的 `removing` 标志维护，AppKernel 不校验 |

### 1.3 AppKernel 内部操作（创建、拆除、事件、读写回调）

| # | file:line | 符号 | 对 `AK_DISK*` 做什么 | 生命周期/所有权假设 | 当前锁 | 风险 |
|---|---|---|---|---|---|---|
| C1 | `lifecycle.c:113-239` | `AkDiskCreate` | 分配对象、注册、启 worker、CREATE_DISK、启 event worker、置 Running、`*out_disk` | 成功后对象归宿主；失败路径自行销毁 | 仅 `disk->Lock` 短暂使用 | 注册后到 `out_disk` 之间可被 sweep 释放（B3） |
| C2 | `lifecycle.c:141-157` | 分配/初始化 | `AkAllocZero`，填 `Session/DiskCtx/DiskOps`，初始化两把锁 | 分配后对象有效 | 无 | 分配成功但后续失败必须销毁；若 sweep 已释放则 double free |
| C3 | `lifecycle.c:166-168` | `AkStateStarting` | 写 `disk->State.Lifecycle` | 对象有效 | `disk->Lock` | 无 |
| C4 | `lifecycle.c:177-182` | `AkSessionRegisterDisk` | 把盘挂进 session 链表、分配 runtime id、`RegisteredInSession=TRUE`、`DiskCount++` | 注册后对象可被 session sweep 看到 | `session->Lock` | B3 的起点 |
| C5 | `lifecycle.c:186-191` | `AkDiskStartWorkers` | 分配 worker 数组/context，context 指向 `disk` | 对象必须存活到 join | 无（worker 创建） | sweep 可在此前释放对象 |
| C5b | `lifecycle.c:10-17,193-199` | `AkDiskPrimeReadAvailability` | 写 `disk->PrimedReadSlotDepth` | 对象有效 | `disk->Lock` | 失败路径随后 stop/destroy；与 sweep 并发则 UAF |
| C6 | `lifecycle.c:201-207` | `AkProtocolCreateDisk` | 使用 `disk->Params`、`disk->Session` | 对象/session 有效 | 无 | sweep/close 可释放 |
| C7 | `lifecycle.c:209-217` | `AkDiskStartEventWorker` | 创建 event worker，context 指向 `disk` | 对象存活到 join | 无 | 同上 |
| C8 | `lifecycle.c:219-237` | 置 Running、发 Online、`*out_disk` | 写状态、入 response 队列、返回指针 | 对象归宿主 | `disk->Lock` | 返回后宿主可直接使用，无引用计数 |
| C9 | `lifecycle.c:19-56` | `AkDiskDestroy` | 停 worker、注销、摘写事件链表、关 StopEvent、`AkDiskWaitLeave`、`AkFree` | 调用方拥有对象且已无其他使用者 | `session->Lock`（注销）、`WriteTrackLock` | 读 `RegisteredInSession` 无锁；与 create/sweep 并发则 double free（B3） |
| C10 | `lifecycle.c:34-36` | 注销分支 | 若 `RegisteredInSession` 则 `AkSessionUnregisterDisk` | 标记准确 | 读无锁，写 `session->Lock` | 标记竞争；读到陈旧 TRUE 会对已摘链表对象再注销 |
| C11 | `lifecycle.c:38-48` | 写事件链表 | 取走 `ActiveWriteEvents` / `FinalizedWriteEvents*` 并释放 | 无并发写 | `WriteTrackLock` | worker 已 join，正常安全 |
| C12 | `lifecycle.c:54-55` | `AkDiskWaitLeave`, `AkFree` | 最终释放对象 | 无 pin/外部引用 | 无 | 释放后任何裸指针都不可再用 |
| C13 | `lifecycle.c:58-62` | `AkDiskDestroyDetached` | 会话 sweep 用，直接销毁 | 调用方已持有拆除权 | 无 | 与 create 并发不安全 |
| C14 | `lifecycle.c:68-96` | `AkDiskTeardownWithStage` / `Teardown` | 置 Closed、销毁 | 调用方拥有拆除权 | `disk->Lock` | 置 Closed 后仍可能被查询；对象随后释放 |
| C15 | `lifecycle.c:98-111` | `AkDiskEmitLifecycleEvent` | 用 `disk->State`/`disk->Session` 入 response 队列 | 对象/session 有效 | 无 | remove 路径在释放前调用，session 由 `TeardownLock` 保活 |
| D1 | `lifecycle.c:271-359` | `AkDiskRemove` | 读 `disk->Session`、拿 `TeardownLock`、置 Removing、停 worker、重试 REMOVE_DISK、发事件、teardown、释放 | 调用方保证盘有效；重复调用应 BUSY | `session->TeardownLock`、`disk->Lock` | B2 的核心 |
| D1b | `lifecycle.c:260-269` | `AkDiskRemoveFatal` | `AkDiskSetLastError(disk, ...)`，debug 断点 | 盘有效 | `disk->Lock` | 在重试循环内调用；若对象被 sweep 释放则 UAF |
| D2 | `lifecycle.c:284` | `session = disk->Session` | 拿锁前解引用盘 | 盘必须有效 | 无 | 第二次调用可能在第一次已释放后执行此读 |
| D3 | `lifecycle.c:291-299` | `AcquireSRWLockExclusive(&session->TeardownLock)` + Removing 检查 | 用会话锁串行拆除 | 盘在锁内仍有效 | `TeardownLock` | 等在锁上的第二调用者拿到锁后盘已释放 |
| D4 | `lifecycle.c:293-303` | `AcquireSRWLockExclusive(&disk->Lock)` | 读/写 `State.Lifecycle` | 盘有效 | `disk->Lock` | 对已释放锁取锁：UAF |
| D5 | `lifecycle.c:307` | `AkDiskSignalWorkerStop` | 置 StopEvent | 盘/worker 有效 | 无（事件） | 若 sweep 已释放则 UAF |
| D6 | `lifecycle.c:311-316` | `AkSessionAcquireTransport` | 用 `disk->Session` 取控制句柄 | session 有效 | `session->Lock` | session 由 `TeardownLock` 保活（若调用方守约） |
| D7 | `lifecycle.c:318-346` | REMOVE_DISK 重试循环 | 用 `disk->Params.TargetId`、`disk->Session` | 盘/session 有效 | 无（重试） | 长等待期间对象被 sweep 释放则后续访问 UAF |
| D8 | `lifecycle.c:349-354` | 置 LastError、发 DiskRemoved | 用盘字段 | 盘有效 | `disk->Lock` / 队列 | 无 |
| D9 | `lifecycle.c:356-357` | `AkDiskTeardown` + 释放 `TeardownLock` | 释放对象，再释放会话锁 | session 由锁保活 | `TeardownLock` | 第二调用者在此后拿到锁即 UAF |
| E1 | `lifecycle.c:361-388` | `AkDiskNotifyDataChanged` | `AkDiskPrepareNotifyDataChanged` + 发命令 | 盘 Running 且已注册 | 见 F7 | B4 |
| E2 | `lifecycle.c:390-428` | `AkDiskReportStagingAdopted` | 同上 + AdoptStagingAck | 失败时盘仍有效 | 见 F7 | B5 |
| E3 | `lifecycle.c:430-442` | `AkDiskQueryState` | 共享锁拷贝 `State` | 盘有效 | `disk->Lock` 共享 | B1 |
| E4 | `lifecycle.c:444-456` | `AkDiskQueryStats` | 共享锁拷贝 `Stats` | 盘有效 | `disk->Lock` 共享 | B1 |
| E5 | `lifecycle.c:465-525` | `AkDiskQueryWaitState` | try 共享锁读 `RegisteredInSession`，放锁后读 7 个原子字段 | 文档称“不保活” | `TryAcquireSRWLockShared` 后立即释放 | B1；放锁后的字段读取本身就有释放窗口 |
| F1 | `state.c:8-37` | `AkDiskEnterHostCallback` / `MustRun` | 登记 `HostCallbacksActive`，闸门关闭时拒绝/仍执行 | 盘有效；停机侧等待计数 | 原子 | 回调闸门是 `disk_ctx` 安全的核心，不保护 `AK_DISK*` |
| F2 | `state.c:49-70` | `AkDiskBlockHostCallbacks` / `HostCallbacksIdle` | 关闸/查空闲 | 盘有效 | 原子 | 无 |
| F3 | `state.c:74-157` | `AkDiskWaitEnter/Transition/Leave` | 写等待阶段探针 | 盘有效 | 原子 | 查询读这些字段时对象可能已释放 |
| F4 | `state.c:179-190` | `AkDiskIsStopRequested` | 读 `disk->StopEvent` | 盘有效 | 无 | worker 持有；sweep 释放前必须 join |
| F5 | `state.c:232-306` | `AkDiskRecordReadSlotPost/…/RecordCommandFailure` | 写 `disk->Stats/State`，命令失败还写 `disk->Session` | 盘/session 有效 | `disk->Lock`、`session->Lock` | 长时间拆除中被 sweep 释放则 UAF |
| F6 | `state.c:396-414` | `AkDiskInitializeState/SetLastError` | 初始化/写状态 | 盘有效 | `disk->Lock` | 无 |
| F7 | `state.c:416-453` | `AkDiskPrepareNotifyDataChanged` | 共享锁读 `State.Lifecycle/Session/TargetId`，放锁后 `AkSessionIsDiskRegistered` | 盘/session 在两步间有效 | `disk->Lock` 后 `session->Lock` | 对象在放锁后释放则 `IsDiskRegistered` 比较的指针已失效；随后调用方继续用 `session` |
| G1 | `disk/event/event.c:66-113` | `AkDiskPostEventSlotAsync` | 用 `disk->Session/Params` 投 event slot | 盘/session 有效 | `session->Lock`（tx id） | event worker join 前对象必须存活 |
| G2 | `event.c:115-180` | `AkDiskHandleEventSlotCompletion` | 调 `disk->DiskOps.on_event(disk->DiskCtx, ...)` | 回调期间 `disk_ctx` 有效 | 回调闸门 | 回调闸门保证 remove 返回后不再回调 |
| G3 | `event.c:181-284` | `AkDiskEventWorkerThreadProc` | 持 `disk` 裸指针循环 | 对象存活到 join | 无 | B3 下 sweep 提前释放则 UAF |
| H1 | `disk/worker/worker.c:31-75` | 等待探针 worker 计数 | 读 worker 句柄数组 | 对象有效 | 无 | 无 |
| H2 | `worker.c:77-114` | `AkDiskAllocateWorkerArrays/FreeWorkerArrays` | 分配/释放 context 数组 | 对象有效 | 无 | 释放后 worker context 悬空，但已 join |
| H3 | `worker.c:134-208` | `AkDiskStartWorkerArray` / `AkDiskStartEventWorker` | context 存 `disk` 指针，`CreateThread` | 对象存活到 join | 无 | B3 |
| H4 | `worker.c:353-415` | `AkDiskSignalWorkerStop` / `AkDiskStopWorkers` | 置事件、join、关闸、释放数组 | 调用方拥有对象；停不下来不返回 | 回调闸门/join | 这是 `disk_ctx` 生命周期的最后一道保证 |
| H5 | `worker.c:417-493` | join 辅助 | 关闭线程句柄，递减探针计数 | 对象有效 | 无 | 无 |
| I1 | `disk/read/batch/batch.c:5-32` | `AkDiskValidateReadSlotEvent` | 读 `disk->Params` | 盘有效 | 无 | worker 持有 |
| I2 | `batch.c:104-118` | `AkDiskBuildReadOp` | 读 `disk->Params/State` | 盘有效 | 无 | worker 持有 |
| I3 | `batch.c:120-167` | `AkDiskCopyReadData` | 经闸门调 `read_bytes(disk->DiskCtx)` | `disk_ctx` 有效 | 回调闸门 | 无 |
| I4 | `batch.c:223-244` | `AkDiskReleaseReadSourceLeases` | 经闸门调 `release_read_sources(disk->DiskCtx)` | `disk_ctx` 有效 | 回调闸门 | 归还类必须执行 |
| I5 | `batch.c:259-336` | `AkDiskIssueReadBatchAsync` | 用 `disk->Session/Params` 投批 | 盘/session 有效 | `session->Lock`（tx id） | worker 持有 |
| I6 | `batch.c:340-527` | `AkDiskHandleReadBatchCompletion` | 校验/构 ack，调 `read_source(disk->DiskCtx)` 或 `read_bytes` | `disk_ctx` 有效 | 回调闸门 | 无 |
| I7 | `batch.c:533-636` | AIMD / flush claim | 读 `disk->Params`、写原子字段 | 盘有效 | 原子 | worker 持有 |
| J1 | `disk/read/worker/worker.c:34-277` | `AkDiskReadWorkerThreadProc` | 持 `disk` 裸指针，循环投批/收割 | 对象存活到 join | 无 | B3 下 UAF |
| J2 | `disk/write/worker/worker.c:32-306` | `AkDiskWriteWorkerThreadProc` | 同上，写路径 | 对象存活到 join | 无 | B3 下 UAF |
| K1 | `disk/write/slot/stage.c:5-22` | `AkDiskValidateWriteSlotHeader` | 读 `disk->Params` | 盘有效 | 无 | worker 持有 |
| K2 | `stage.c:33-50` | `AkDiskReleaseWriteSlotBuffer` | 经 `MustRun` 调 `release_write_slot_buffer(disk->DiskCtx)` | `disk_ctx` 有效 | 回调闸门 | 无 |
| K3 | `stage.c:52-143` | `AkDiskStageFilledWriteSlot` | 调 `write_target` / `acquire_write_slot_buffer` / `stage_write`，均带 `disk->DiskCtx` | `disk_ctx` 有效 | 回调闸门 | 无 |
| L1 | `disk/write/slot/batch.c:91-165` | `AkDiskPostWriteBatchAsync` | 用 `disk->Session/Params` 投批 | 盘/session 有效 | `session->Lock`（tx id） | worker 持有 |
| L2 | `batch.c:171-202` | `AkDiskReleaseWriteBatchTargets` | 经 `MustRun` 调 `release_write_targets` | `disk_ctx` 有效 | 回调闸门 | 无 |
| L3 | `batch.c:204-221` | `AkDiskCancelActiveWriteBatch` | 用 `disk->Params` 取消 slot | 盘有效 | 无 | worker 持有 |
| L4 | `batch.c:223-336` | `AkDiskHandleWriteBatchCompletion` | 校验槽、暂存、组 ack、`ApplyWriteAckResult` | 盘有效 | `WriteTrackLock` 内层 | worker 持有 |
| M1 | `disk/write/slot/finalize.c:5-105` | `AkDiskApplyWriteAckResult` | 改 `ActiveWriteEvents`，发 Final 事件 | 盘有效 | `WriteTrackLock` | worker 持有 |
| M2 | `disk/write/track/track.c:5-35` | `AkDiskEmitWriteFinalEvent` | 用 `disk->State/Params/Session` 入 response 队列 | 盘/session 有效 | 队列锁 | worker 持有；sweep 释放前必须 join |
| M3 | `track.c:37-233` | 查找/记忆/finalize/ensure/free 链表 | 改 `disk->ActiveWriteEvents/Finalized*` | 盘有效 | `WriteTrackLock` | 无 |
| N1 | `disk/write/slot/tuning.c:8-112` | AIMD / flush claim | 读 `disk->Params`、写原子字段 | 盘有效 | 原子 | worker 持有 |
| N2 | `disk/state/state.c:308-316` | `AkDiskSetBroken` | 写 `disk->State` | 盘有效 | `disk->Lock` | worker 持有 |
| N3 | `state.c:324-394` | `AkDiskValidateParams` | 只读入参 | 与盘无关 | — | 无 |

### 1.4 会话级清扫与注册

| # | file:line | 符号 | 对 `AK_DISK*` 做什么 | 生命周期/所有权假设 | 当前锁 | 风险 |
|---|---|---|---|---|---|---|
| P1 | `session.c:221-261` | `AkSessionDestroyLocked` | 遍历 `DiskListHead`，对每个 `disk` 调 `AkDiskDestroyDetached` | 调用方持 `TeardownLock`；链表稳定 | `TeardownLock`；遍历不持 `session->Lock` | create 可并发插入/注销链表（B3）；遍历到已释放节点 |
| P2 | `session.c:230-240` | 遍历/`next_disk` | 先存 `disk->SessionNext` 再销毁 | 节点在销毁前有效 | 无 | 并发注销会改 `SessionNext`，丢节点/读到 NULL |
| P3 | `session.c:242` | `DiskListHead = NULL` | 清空链表 | 所有盘已释放 | 无 | 并发 create 刚插入的盘会被覆盖丢失（泄漏/UAF） |
| P4 | `session.c:263-274` | `AkSessionDestroy` | 取 `TeardownLock`，销毁，释放 session | 调用方不再使用 session | `TeardownLock` | 释放后任何等待该锁的线程 UAF |
| P5 | `session.c:276-292` | `AkSessionDiskTargetExistsLocked` | 遍历链表比较 `disk->State.TargetId` | 调用方持 `session->Lock` | `session->Lock` | create 并发销毁会留下悬空节点 |
| P6 | `session.c:533-603` | `AkSessionClose` | 取 `TeardownLock`、停心跳、REMOVE_ALL、`AkSessionDestroyLocked`、`AkFree(session)` | 不与盘 API 并发 | `TeardownLock`、`session->Lock` | 与 B2 同类：新到达的 remove 等在锁上，close 释放 session 后拿到锁 |
| P7 | `session.c:545-601` | close 的锁区间 | `TeardownLock` 从入口一直持到 `AkFree` 前 | 阻塞所有 sweep/remove | `TeardownLock` | 长拆除期间新调用全部堆积；释放后集中踩悬空 |
| P8 | `session.c:605-684` | `AkSessionRemoveAllDisks` | 取 `TeardownLock`、发 REMOVE_ALL、快照链表、逐盘 teardown | 与单盘 remove/close 串行；不与 create 串行 | `TeardownLock`、`session->Lock` | B3；快照容量/内容可能过期 |
| P9 | `session.c:644-646` | `capacity = State.DiskCount` | 共享锁读盘数 | 盘数在快照前稳定 | `session->Lock` 共享 | create 可在读完后加盘，导致数组过小/漏盘 |
| P10 | `session.c:660-668` | 填充 `disks[]` | 共享锁遍历链表 | 链表节点有效 | `session->Lock` 共享 | create 失败销毁会留下已释放节点 |
| P11 | `session.c:673-678` | 逐盘 `AkDiskTeardownWithStage` | 释放快照中的盘 | 每个指针仍有效 | 无（teardown 内部） | 与 create 并发则 UAF；快照中可能重复/悬空 |
| P12 | `session.c:781-818` | `AkSessionRegisterDisk` | 检查 session Running、target 唯一、插链表、`RegisteredInSession=TRUE`、`DiskCount++` | 调用方仍持有盘所有权 | `session->Lock` | 检查 Running 与插入之间 close 可置 Closing；插入后 sweep 可释放（B3） |
| P13 | `session.c:820-846` | `AkSessionIsDiskRegistered` | 共享锁遍历链表比较指针 | 盘指针可安全比较（不解引用） | `session->Lock` 共享 | 若盘已释放，比较结果无意义；调用方随后可能继续用盘 |
| P14 | `session.c:848-876` | `AkSessionUnregisterDisk` | 从链表摘除、`DiskCount--`、`RegisteredInSession=FALSE` | 盘有效 | `session->Lock` | 对已释放盘调用则 UAF；无条件写 FALSE 可能覆盖新一轮状态 |
| P15 | `session.c:686-712` | `AkSessionQueryState/Stats` | 拷贝 session 状态（含 `DiskCount`） | session 有效 | `session->Lock` 共享 | 无盘指针 |
| P16 | `session.c:714-755` | `AkSessionAcquireTransport` / `IsTransportAvailable` | 取控制句柄/可用性 | session 有效 | `session->Lock` | remove 用它；session 由 `TeardownLock` 保活 |

### 1.5 BackendRust 的裸指针存储与所有 FFI 带盘指针的调用

| # | file:line | 符号 | 对盘句柄/`disk_ctx` 做什么 | 生命周期/所有权假设 | 当前锁 | 风险 |
|---|---|---|---|---|---|---|
| Q1 | `windows/BackendRust/src/appkernel.rs:63-66` | `struct AkDisk { _private: [u8;0] }` | FFI opaque 类型 | 不 deref | — | 实际值是 id/指针，Rust 侧无校验 |
| Q2 | `appkernel.rs:309-329` | FFI 声明 | `AkCreateDisk`、`AkRemoveDisk`、`AkNotify`、`AkReport`、`AkQueryState/WaitState` 全部接收 `*mut AkDisk` | 调用方只在 runtime 表内 handle 非零时调用 | — | 没有 `AkQueryDiskStats` 声明（未使用） |
| Q3 | `runtime/model.rs:20-33` | `DiskLifecycleState.handle: usize` | 保存 `AK_DISK*` 数值 | 插入表到 remove 成功之间有效 | runtime `RwLock` | 与 `removing/removed/creating` 分字段维护，存在窗口 |
| Q4 | `runtime/model.rs:20-33` | `creating/removing/removed` | 建盘窗口/拆除所有权/已拆标记 | `creating` 时无 handle；`removing` 时 handle 可能已释放；`removed` 表示 FFI 已完成但媒体未释放 | runtime `RwLock` | 诊断只看 handle，不看 `removing`（B1） |
| Q5 | `runtime/model.rs:59-96` | `DiskRuntime` | 持有 `Inner`、media、staging、租约计数 | 由 `Arc<RwLock<...>>` 保活 | runtime 锁 | 不是盘句柄本身，但 `disk_ctx` 指向它 |
| Q6 | `runtime/model.rs:143-170` | `Inner.session/create_gate/disk_runtimes/closing` | session 数值、建盘门、target→runtime 表 | session 由 close 串行；map 由自身锁 | `session`/`create_gate`/`disk_runtimes` 锁 | B6；map 中 runtime 的 handle 与 AppKernel 对象生命周期不同步 |
| Q7 | `runtime/disks.rs:130-174` | `make_managed_disk_snapshot` | 读 runtime 锁，检查 `handle != 0 && !removing`，调 `AkQueryDiskState` | runtime 读锁阻止自己的 remove 置 `removing` | runtime 读锁 + FFI | 对 BackendRust 自己的 remove 安全；对 AppKernel 内部 sweep 不安全 |
| Q8 | `runtime/disks.rs:176-210` | `discard_all_disk_runtime_state` | 清 handle，取媒体，清 map | `AkClose` 后所有盘已释放 | runtime 写锁 | 与仍在 `release_disk_media` 的 remove 并发时可能双重 take/discard（非 UAF） |
| Q9 | `runtime/disks.rs:222-366` | `try_create_managed_disk` | `create_gate`（232）、门内读 session（244）、插 map（279-314）、`AkCreateDisk`（320-327）、写 handle（346-348） | 门内 session 有效；插入的 runtime 在 create 完成前可见（`creating`） | create_gate + map + runtime 锁 | B6 已修；AppKernel 侧仍无 create/sweep 门（B3） |
| Q10 | `runtime/disks.rs:392-409` | `notify_managed_disk_data_changed` | 闭包调用 `AkQueryDiskState`、`AkNotifyDiskDataChanged` | runtime 查找 + handle 检查 | runtime 读锁 | 见 Q12 |
| Q11 | `runtime/disks.rs:461-475` | `remove_managed_disk_with` | 读 session、查 `closing`、按 target 查 runtime | session 有效 | session 锁 | 检查与 close 置位之间无门（但 close 会等 create_gate） |
| Q12 | `runtime/disks.rs:497-592` | `remove_disk_runtime` | 循环检查 `removing/removed/creating/handle`，置 `removing`（533），`AkRemoveDisk(handle)`（540），成功后清 handle（563）、置 `removed`（567）、释放媒体（569）、摘表（570） | `AkRemoveDisk` 成功即对象已释放；失败则 handle 仍可用 | runtime 写锁分段 | Q4/B1 窗口；`DEVICE_BUSY` 失败路径保留可能已失效的 handle（546-558） |
| Q13 | `runtime/disks.rs:594-628` | `remove_all_managed_disks_internal` | 快照 runtime，逐个 `remove_disk_runtime`；`Err` 时清 handle（618-622） | close 已停提交线程 | map + runtime 锁 | `Err` 清 handle 可能掩盖 AppKernel 已释放但本地媒体未释放 |
| Q14 | `runtime/disks.rs:647-706` | `release_disk_media` | 等媒体/直写归还，锁内 take media/staging，锁外 adopt/discard | 拆除方独占 | runtime 写锁 + 等待 | 与 Q8 并发可能双重 take |
| Q15 | `runtime/disks.rs:756-837` | `notify_managed_disk_data_changed_with` | 读 handle（784），检查 `removing`，持读锁调 Query（787）和 Notify（818） | 读锁阻止自己的 remove 置 `removing` | runtime 读锁 + FFI | 对内部 remove 安全；若 AppKernel 侧被 sweep 释放则 UAF |
| Q16 | `runtime/disks.rs:1142-1174` | `report_managed_disk_staging_adopted` | 读 handle（1154），检查 `removing`，持读锁调 `AkReportStagingAdopted`（1163） | 同上 | runtime 读锁 + FFI | 同上；NOT_FOUND 目前被当作普通失败 |
| Q17 | `runtime/callbacks.rs:32-108` | `host_read_bytes` | `disk_ctx` 强转 `*const RwLock<DiskRuntime>` | `disk_ctx = Arc::as_ptr(&runtime)`，回调期间 runtime 存活 | runtime 锁 | 依赖回调闸门/worker join；不是句柄表能替代的 |
| Q18 | `callbacks.rs:113-151` | `host_acquire_write_slot_buffer` / `release_write_slot_buffer` | 同上 | 同上 | runtime 锁 | 归还类必须执行 |
| Q19 | `callbacks.rs:153-242` | `host_stage_write` | 同上，且检查 `closing/removing` | 同上 | runtime 写锁 | 无 |
| Q20 | `callbacks.rs:244-272` | `host_on_disk_event` | 同上，克隆 `Inner` 入队 | 同上 | runtime 读锁 | 事件回调与 remove 的闸门 |
| Q21 | `callbacks.rs:278-350` | `host_read_source` / `release_read_sources` | 同上；`disk_ctx` 用于租约计数 | 同上 | runtime 读锁 + 原子 | 无 |
| Q22 | `callbacks.rs:357-439` | `host_write_target` / `release_write_targets` | 同上 | 同上 | runtime 读锁 + 原子 | 无 |
| Q23 | `callbacks.rs:441-451` | `AK_DISK_OPS` 静态表 | 所有回调都接收 `disk_ctx` | 与 `AK_DISK*` 生命周期独立 | — | 重构不得把 `disk_ctx` 改成句柄查表 |
| R1 | `runtime/diagnostics.rs:124-170` | `try_worst_disk_wait_state` | 遍历 map，`handle != 0`（139）即调 `AkQueryDiskWaitState`（147） | runtime `try_read` 保活 | map try_lock + runtime try_read | **B1 具体命中点**：不检查 `removing`，FFI 已释放/将释放时仍调用 |
| R2 | `runtime/diagnostics.rs:220-275` | `fill_disk_runtime_counts` | `handle != 0`（231/256）即调 `AkQueryDiskState`（236/261） | 同上 | runtime try_read | **B1 具体命中点**；poisoned 分支同样不检查 |
| R3 | `runtime/lifecycle.rs:62-247` | `open` | 读/写 `Inner.session` 数值，`AkOpen` | close 不能并发 | `session` 锁、close_gate | 与 B6 配套；session 指针裸存 |
| R4 | `runtime/lifecycle.rs:292-386` | `close` / `close_inner` | 置 closing、取 `create_gate`（327-331）、join、`remove_all`（368）、`AkClose`（374）、清 session（375）、`discard_all`（378） | 关闭 owner 唯一 | close_gate/create_gate/session 锁 | 与 Q12/Q8 的 `removed` 提前返回存在本地释放竞态 |
| R5 | `runtime/dispatch.rs:158-272` | `run_signal_loop` | 每轮读 session 数值后多次 FFI | close join 该线程后才 `AkClose` | session 锁 | 无盘指针；但说明“先读句柄再多次使用”的同类模式 |
| R6 | `runtime/tests.rs:307-361` | `create_acquires_create_gate_before_reading_session` | 回归 B6 | — | — | 当前工作区新增，旧实现会失败 |
| R7 | `windows/rust-cli/src/cli/test/mod.rs:794-798` | `is_retryable_remove` | 把 `RemoveFailed(DEVICE_BUSY)` 等视为可重试 | BackendRust 错误映射 | — | 句柄表后 `NOT_FOUND` 应视为已删除而非可重试 |
| R8 | `windows/Layer3AppKernelProbe/Layer3AppKernelProbe.cpp:29-34,61,585,595,622,664` | 独立 C++ 宿主 | 存 `AK_DISK*`、传 `disk_ctx`、查询 stats、remove | 单线程控制面；remove 后不再用 | — | 兼容性消费者；不 deref 句柄，id 化不影响 |

### 1.6 文档/契约中暴露 `AK_DISK*` 的位置

| # | file:line | 内容 | 需要随重构更新的点 |
|---|---|---|---|
| S1 | `windows/AppKernel/AppKernel-SDK文档.md:86` | opaque handle 列表 | 明确“句柄值不可解引用、不可比较，失效后返回 NOT_FOUND” |
| S2 | `AppKernel-SDK文档.md:289-300` | `AkClose` 后置条件、不得与 remove 并发 | 若采用 pin/wait，更新“返回即释放”为“返回即所有句柄失效；对象内存可在 pin 归还后回收” |
| S3 | `AppKernel-SDK文档.md:613-647` | `AkRemoveDisk` 六步语义、BUSY、成功即释放 | 重写 BUSY/NOT_FOUND 定义；删除“按成功返回就重试同一指针”的模糊表述 |
| S4 | `AppKernel-SDK文档.md:649-702` | Report/Notify 入口约束 | 增加“无效句柄返回 NOT_FOUND，不再要求调用方先证明存活” |
| S5 | `AppKernel-SDK文档.md:703-778` | QueryState/Stats | 增加失效返回 |
| S6 | `AppKernel-SDK文档.md:780-862` | QueryWaitState 的“不保活”段落 | 改为“lookup+pin 后查询；失效 NOT_FOUND；不会等待拆除锁” |
| S7 | `AppKernel-SDK文档.md:864-960` | `AK_DISK_OPS` / `disk_ctx` | 明确 `disk_ctx` 与句柄生命周期独立，仍由 worker join + 回调闸门保证 |
| S8 | `windows/AppKernel/AppKernel设计文档.md:117-125` | 句柄模型 | 改为“不透明 id” |
| S9 | `AppKernel设计文档.md:199-210` | 删盘顺序 | 增加 create/sweep 门的顺序 |
| S10 | `AppKernel设计文档.md:300-323` | 线程/并发规则 | 增加“公开 API 内部 pin；宿主无需额外保活” |
| S11 | `docs/protocols/driver-app/close-invariants.md:12-17` | App 侧共用拆卸锁、不得并发 close/remove | 记录新的 `LifecycleLock` 与句柄表；说明旧“调用方守约”降级为 session 生命周期约定 |
| S12 | `docs/protocols/driver-app/close-invariants.md:48` | `I5` 实例快照 | 在用户态增加对应“代际/retire”检查的描述 |
| S13 | `windows/BackendRust/BackendRust-SDK文档.md:237,283-307,356-378` | handle/creating/RemoveError/notify 约束 | 更新 handle 为 id、NOT_FOUND 处理、remove 三态 |
| S14 | `windows/AppKernel/include/appkernel.h:372-376` | QueryWaitState 注释 | 重写调用约束 |

---

## 2. 阻断项的精确竞态

### 2.1 B1：query-after-free

#### 2.1.1 直接路径（BackendRust 诊断）

线程 Q（诊断）：

1. `fill_disk_runtime_counts` 取得 `runtime.try_read()`（`diagnostics.rs:227`）。
2. 看到 `runtime.lifecycle.handle != 0`（`diagnostics.rs:231`），取出 handle（`:237`）。
3. 调用 `AkQueryDiskState(handle, ...)`（`:236-240`）。

线程 R（拆除）：

1. `remove_disk_runtime` 取 runtime 写锁，置 `guard.lifecycle.removing = true`（`disks.rs:533`），读出 handle（`:534`），放锁。
2. 调 `AkRemoveDisk(handle)`（`disks.rs:540`）。
3. AppKernel `AkDiskRemove` 走 `AkDiskTeardown` → `AkDiskDestroy` → `AkFree(disk)`（`lifecycle.c:356`, `:88`, `:55`）。
4. 直到 R 重新取写锁清 `handle = 0`（`disks.rs:561-563`）之前，handle 数值仍然非零。

窗口：R 在步骤 2-4 之间；Q 在步骤 2 之后进入。Q 的 runtime `try_read` 可以成功，因为 R 已经放掉了写锁。Q 看不到 `removing` 检查（`diagnostics.rs:139/231` 只看 handle），于是对已释放的 `disk->Lock` 调用 `AcquireSRWLockShared`（`lifecycle.c:438`），对已释放的 `disk->State/Stats` 做拷贝。这是确定的 UAF。

`try_worst_disk_wait_state` 同构（`diagnostics.rs:139-151`），且它恰好是拆除期最需要调用的探针，命中概率最高。

`make_managed_disk_snapshot`（`disks.rs:130-174`）在 `runtime` 读锁内调用，并在 `:157` 额外要求 `!removing`，所以它不会被 BackendRust 自己的 remove 命中；但它不能防 AppKernel 内部 sweep（B3）或其他宿主。

#### 2.1.2 查询函数自身的窗口（即使调用方“守约”）

`AkDiskQueryWaitState`：

1. `TryAcquireSRWLockShared(&disk->Lock)`（`lifecycle.c:478`）。
2. 读 `disk->RegisteredInSession`（`:481`）。
3. **放锁**（`:482`）。
4. 在 `:488-515` 继续读 `disk->WaitStage/WaitTargetId/...` 七个字段。

如果 teardown 在步骤 3 和 4 之间拿到写锁、注销并释放对象，步骤 4 就是 UAF。文档 `AppKernel-SDK文档.md:851-857` 声称“对象释放后句柄不再有效，本函数不负责保活”，但这里的问题不是调用方用了旧句柄，而是函数自己在拿到“仍注册”之后又把对象放走了。

`AkDiskQueryState/Stats` 在持有共享锁期间拷贝，单次调用内没有这个放锁窗口；但取锁之前对象是否已释放，仍然无法判断。

#### 2.1.3 契约现状

`include/appkernel.h:372-376` 和 `AppKernel-SDK文档.md:849-857` 把保活责任完全推给调用方。BackendRust 诊断路径违反了这个约定，而 AppKernel 无法检测。任何“在 remove 期间做一次只读快照”的需求都会命中。

---

### 2.2 B2：第二次 remove 在 `TeardownLock` 上等待后触碰已释放盘

线程 A、B 同时 `AkDiskRemove(H)`：

A：
1. 读 `session = H->Session`（`lifecycle.c:284`）。
2. `AcquireSRWLockExclusive(&session->TeardownLock)`（`:291`）。
3. `AcquireSRWLockExclusive(&H->Lock)`（`:293`），检查 `Lifecycle`，置 `AkStateRemoving`（`:294-301`）。
4. 发停止信号（`:307`）、重试 REMOVE_DISK（`:318-346`）。
5. `AkDiskTeardown(H)`（`:356`）→ `AkDiskDestroy` → `AkFree(H)`（`:55`）。
6. `ReleaseSRWLockExclusive(&session->TeardownLock)`（`:357`）。

B 的两种到达方式：

- **B 在 A 释放后读 `disk->Session`**：`lifecycle.c:284` 直接读已释放内存。
- **B 在 A 释放前读了 `disk->Session`，然后阻塞在 `:291`**：A 释放对象并释放锁后，B 从 `AcquireSRWLockExclusive` 返回，立刻在 `:293` 对已释放的 `H->Lock` 取锁。UAF。

`Removing`/`Closed` 的检查（`:294-300`）本应返回 `AK_STATUS_DEVICE_BUSY`，但它必须先取 `disk->Lock`，而 `disk->Lock` 位于已被 `AkFree` 的对象里。因此这个 BUSY 分支对“第一次已经完成”的重复调用**永远不可能安全到达**。

`AppKernel-SDK文档.md:635` 写着“该盘已经处于 Removing 或 Closed 时返回 BUSY”，`:639` 又写“不要因为成功就重试同一个 `AK_DISK*`”，两条合起来仍然假设调用方知道第一次是否完成；并发调用无法满足。

BackendRust 的 `removing/removed`（`disks.rs:506-518`）只在 BackendRust 自己的删除路径内防止第二次 FFI 调用。以下路径绕过它：

- `AkSessionRemoveAllDisks` / `AkSessionClose` 内部直接 teardown（`session.c:673-678`, `:230-240`）。
- 其他宿主直接调用 `AkRemoveDisk`（C++ Layer3 probe 是单线程，但 API 没有限制）。
- BackendRust 自己收到 `DEVICE_BUSY` 时保留 handle 并稍后重试（`disks.rs:546-558`）；如果 BUSY 来自另一个正在释放对象的拆除者，这个 handle 在重试时已经悬空。

同类问题也会发生在 `AkClose`：`AkSessionClose` 取 `TeardownLock`（`session.c:545`），销毁并 `AkFree(session)`（`:600-602`）。一个在 `:545` 阻塞的新 `AkRemoveDisk` 会在 close 释放 session 后拿到一把已释放的锁。文档 `close-invariants.md:16-17` 用“调用方不得并发”回避了它，但锁的存在暗示了串行化，实际不能保护新到达者。

---

### 2.3 B3：create/register 与 sweep 竞态

`AkDiskCreate` 的发布顺序（`lifecycle.c:113-239`）：

1. 分配对象（`:141`）。
2. 初始化（`:146-157`）。
3. `AkSessionRegisterDisk`（`:177-182`）——**此时盘已经进入 `session->DiskListHead`，`DiskCount++`，对 sweep 可见。**
4. 启动 read/write worker（`:186-191`）。
5. `AkDiskPrimeReadAvailability`（`:193`）。
6. `AkProtocolCreateDisk`（`:201`）。
7. 启动 event worker（`:209`）。
8. 置 Running、发 Online、`*out_disk = disk`（`:219-237`）。

`AkSessionRemoveAllDisks`（`session.c:605-684`）：

1. 取 `TeardownLock`（`:620`）。
2. 发 REMOVE_ALL（`:629`）。
3. 读 `DiskCount` 分配数组（`:644-646`）。
4. 再取 `session->Lock` 快照链表（`:660-668`）。
5. 逐盘 `AkDiskTeardownWithStage`（`:673-678`）——停 worker、注销、释放。

`AkDiskCreate` **完全不取 `TeardownLock`**。因此：

- 步骤 3 之后、步骤 4-8 之前，sweep 可以快照到该盘并 `AkDiskTeardownWithStage`。`AkDiskDestroy` 会 `AkDiskStopWorkers`（此时 worker 数组可能只分配了一半）、`AkSessionUnregisterDisk`、`AkFree`。create 随后在 `:186` / `:201` / `:209` / `:237` 继续读写已释放对象。
- 即使 sweep 在 `:237` 之后才跑，`*out_disk` 已经把指针交给宿主，对象随后被释放；宿主以为建盘成功。
- `AkSessionClose` 同理：`AkSessionClose` 先置 `session->State.Lifecycle = AkStateClosing`（`session.c:549-554`），`AkSessionRegisterDisk` 在 `:794-797` 会拒绝新的注册。但一个在置 Closing 之前已经完成注册的 create 仍在 `:186-237` 继续，close 的 `AkSessionDestroyLocked`（`:230-240`）会释放它。这里没有“注册时已检查 Running”能救，因为检查与后续使用之间没有锁。
- `AkSessionDestroyLocked` 遍历链表时不持 `session->Lock`（`:230-240`），而 create 的注册/失败注销会取 `session->Lock` 改 `DiskListHead/SessionNext`（`session.c:807-808`, `:863-864`）。这是链表数据竞争，可能丢节点、重复释放或遍历到已释放节点。
- `AkSessionRemoveAllDisks` 的 `capacity = DiskCount` 与随后遍历之间，create 可以加盘：如果盘数变大，数组装不下，循环 `count < capacity` 会漏掉新盘，函数仍返回 SUCCESS，但 session 里还有盘；如果 create 在快照与 teardown 之间失败并自我销毁，快照里可能留下已释放指针，teardown UAF。
- `AkDiskDestroy` 读 `disk->RegisteredInSession`（`lifecycle.c:34`）没有取任何锁，而 `AkSessionRegisterDisk`/`UnregisterDisk` 在 `session->Lock` 下写它（`session.c:809`, `:874`）。这是 C 层面的数据竞争。

BackendRust 的 `create_gate`（`disks.rs:232`）只把自己的 `try_create_managed_disk` 与自己的 `close_inner`（`lifecycle.rs:327-331`）串行，无法保护：

- 其他宿主直接调用 `AkRemoveAllDisks` / `AkClose`；
- BackendRust 自己的 `remove_managed_disk_with` 与 create 的并发（`remove_managed_disk_with` 不取 `create_gate`）。
- AppKernel 内部任何 sweep。

因此 create/sweep 门必须下沉到 AppKernel。

---

### 2.4 B6：BackendRust 在 create_gate 之前读 session

旧实现（`git diff` 显示在 `disks.rs` 原 `:228` 左右）：

```rust
let session = *self.inner.session.lock()...;   // 门外的旧指针
if session == 0 { return Err(...); }
let _create_guard = self.inner.create_gate.lock()...;
...
AkCreateDisk(session as *mut AkSession, ...)   // 仍用门外读到的值
```

竞态：

1. T1（create）在门外读到旧 session `S`。
2. T2（close）：置 `closing=true`，取 `create_gate`，join 提交/信号线程，`remove_all`，`AkClose(S)`（`lifecycle.rs:374`），把 `Inner.session` 清 0（`:375`），释放 `create_gate`；`CloseOwnerGuard` 随后把 `close_gate.phase` 置 `Closed`。
3. T3（open）：看到 phase 不是 `Closing`（此时可能已是 `Closed`），安装新 session `S2`，`closing=false`（`lifecycle.rs:62-93`）。
4. T1 这时才拿到 `create_gate`，检查 `closing` 为 false，继续用旧 `S` 调 `AkCreateDisk` → 对已 `AkClose` 的 session UAF。

当前工作区已把 session 读取移到 `create_gate` 之后（`disks.rs:232-244`），并新增回归测试 `tests.rs:307-361`。这个修法是必要的，但只覆盖 BackendRust 自己的 create/close/open；AppKernel 的公开 API 仍然不保护“调用方在 close 后继续使用旧 session”。

---

### 2.5 审计中额外发现的寿命问题（应与 B1-B3 一并修）

| 编号 | 位置 | 问题 |
|---|---|---|
| B4 | `state.c:481` vs `session.c:809/874`, `lifecycle.c:34` | `RegisteredInSession` 在 `session->Lock` 下写，却在 `disk->Lock` 或完全无锁下读；跨锁数据竞争。查询可能读到 TRUE 后对象已释放。 |
| B5 | `lifecycle.c:478-515` | `AkQueryDiskWaitState` 放锁后继续读对象字段；自身就有释放窗口（见 2.1.2）。 |
| B7 | `session.c:545-602` | `AkClose` 释放 session 后，任何在 `TeardownLock` 上等待的新调用会拿到已释放的锁。文档靠“调用方不得并发”规避，但锁语义有误导性。 |
| B8 | `disks.rs:514-518` + `lifecycle.rs:368-378` | `removed=true` 的调用者提前返回 `Ok(None)`，close 可以继续 `AkClose` 并 `discard_all_disk_runtime_state`；而真正的拆除方还在 `release_disk_media`（`disks.rs:569`）。两条路径可能同时对同一 media 做 take/adopt/discard，造成数据丢失或媒体所有权错乱（不是 UAF）。 |
| B9 | `disks.rs:546-558` | `AkRemoveDisk` 返回 `DEVICE_BUSY` 时保留 handle 并允许重试。如果 BUSY 来自另一个正在释放对象的拆除者，重试时 handle 已悬空。新模型应把“拆除权在别处”与“句柄已失效”分开。 |
| B10 | `session.c:230-240`, `:660-668` | sweep 遍历链表时 create 可并发改链表；快照容量/内容都可能过期（见 2.3）。 |

---

## 3. decision B 的对象模型：建议方案

### 3.1 两个候选对比

| 维度 | A. 不透明句柄表 + pin/refcount + retire | B. 指针对象 + 公开 `AkDiskPin/Unpin` + retire |
|---|---|---|
| 失效检测 | lookup 失败即 `NOT_FOUND`，不解引用旧值 | `AkDiskPin(旧指针)` 仍需先解引用/查表；没有表就不安全 |
| 调用方改动 | 无（现有签名不变） | 每个宿主、每个调用点都要配对 Pin/Unpin |
| 漏 Unpin 后果 | 内部 pin 由 API 自己配对，不会漏 | 对象/会话泄漏；拆除无限等待 |
| 并发 remove | 表内 CAS/状态，第二次得 BUSY/NOT_FOUND | 仍需对象内 CAS；旧指针可能已释放 |
| 诊断查询 | lookup+pin 后可安全读；retire 后 NOT_FOUND | 查询前必须先 pin；诊断路径要改 |
| 热路径成本 | 一次 hash lookup + 原子增减（控制面可接受） | 无 lookup，但有公开协议和泄漏风险 |
| ABI | 值语义从“指针”变“id 编码”，仍 opaque | 新增导出，ABI 扩大 |
| 结论 | **推荐** | 不推荐（除非明确要求零查表开销） |

方案 B 的唯一优势是避免查表。但要让 `Pin` 对失效指针安全，仍然需要一张“指针→对象”的表或永不回收的句柄槽；这等于 A 再加一套宿主可见的引用计数协议。当前所有调用点（BackendRust、Layer3 probe、未来的 C/C++ 宿主）都按“拿到句柄后直接用”编写，方案 B 会引入大量容易漏掉的契约。

### 3.2 推荐结构

```c
/* 公开头文件仍然只有 opaque 类型 */
typedef struct AK_DISK AK_DISK;   /* 值 = (ULONG_PTR)((id << 1) | 1)，不可解引用 */

/* 内部 */
typedef UINT64 AK_DISK_ID;

typedef struct AK_DISK_OBJECT AK_DISK_OBJECT;

typedef struct AK_DISK_ENTRY {
    AK_DISK_ID Id;
    struct AK_SESSION* Session;      /* 仅用于归属/诊断，不用于校验 */
    AK_DISK_OBJECT* Object;
    volatile LONG Refs;              /* 表自身 1 + 每次 pin */
    volatile LONG Retired;           /* bucket 独占锁内置 1；读取用原子比较 */
    struct AK_DISK_ENTRY* SessionNext;
} AK_DISK_ENTRY;
```

- `AK_DISK_OBJECT` 就是现在的 `struct AK_DISK`（字段基本不变）。
- 句柄表：全局 hash（例如 256 个 bucket，每 bucket 一把 `SRWLOCK`），key 为 `AK_DISK_ID`。
- `AK_DISK*` 的值只作为 id 的载体，任何代码都不允许解引用它。
- `Id == 0` 保留为无效；`NULL` 返回 `AK_STATUS_INVALID_PARAMETER`，非零未知 id 返回 `AK_STATUS_NOT_FOUND`。

### 3.3 lookup / pin / retire / free

```c
AK_STATUS AkDiskLookupPin(AK_DISK* handle, AK_DISK_ENTRY** out_entry) {
    if (handle == NULL) return AK_STATUS_INVALID_PARAMETER;
    AK_DISK_ID id = Decode(handle);
    Bucket* b = &g_buckets[id % N];
    AcquireSRWLockShared(&b->Lock);
    AK_DISK_ENTRY* e = Find(b, id);
    if (e == NULL || e->Retired) {
        ReleaseSRWLockShared(&b->Lock);
        return AK_STATUS_NOT_FOUND;
    }
    InterlockedIncrement(&e->Refs);       /* pin */
    ReleaseSRWLockShared(&b->Lock);
    *out_entry = e;
    return AK_STATUS_SUCCESS;
}

void AkDiskUnpin(AK_DISK_ENTRY* e) {
    if (InterlockedDecrement(&e->Refs) == 0) {
        FreeObjectAndEntry(e);             /* 最后一个 pin 负责回收 */
    }
}

AK_STATUS AkDiskRetire(AK_DISK_ENTRY* e) {
    Bucket* b = &g_buckets[e->Id % N];
    AcquireSRWLockExclusive(&b->Lock);
    if (e->Retired) { Release...; return AK_STATUS_NOT_FOUND; }
    e->Retired = TRUE;
    RemoveFromBucket(b, e);
    ReleaseSRWLockExclusive(&b->Lock);

    /* 若 entry 已注册，从 session 链表摘除；调用方此时持 LifecycleLock。 */
    AkDiskUnlinkFromSession(e);

    /* 表自身的那一份引用 */
    if (InterlockedDecrement(&e->Refs) == 0) {
        FreeObjectAndEntry(e);
    }
    return AK_STATUS_SUCCESS;
}
```

线性化点：

- lookup 在 bucket 共享锁内“找到且未 retire”并递增 `Refs`。
- retire 在 bucket 独占锁内“标记 Retired 并摘除”，之后任何 lookup 都不可能再拿到它。
- 释放由最后一次 `Refs` 递减到 0 的线程完成，保证没有 pin 时才会 `AkFree`。

`AkRemoveDisk` 的用法：

```c
AK_STATUS AkRemoveDisk(AK_DISK* h) {
    AK_DISK_ENTRY* e;
    /* 先 lookup+pin：句柄是纯 id，lookup 不需要 session 仍然有效。
       pin 之后 entry/object/session 都由 refcount 保活。 */
    status = AkDiskLookupPin(h, &e);
    if (status != SUCCESS) return status;          /* 无效/已 retire -> NOT_FOUND */

    /* 再拿 session 生命周期门。close 不能在持有独占门时等 pin，
       否则会与本行形成死锁；close 的顺序见 3.5。 */
    AcquireSRWLockShared(&e->Session->LifecycleLock);

    /* 等门期间第一个 remove 可能已经 retire 了本 entry。 */
    if (AkDiskEntryIsRetired(e)) {
        ReleaseSRWLockShared(&e->Session->LifecycleLock);
        AkDiskUnpin(e);
        return AK_STATUS_NOT_FOUND;
    }

    /* 在对象锁内 CAS 拆除所有权 */
    AcquireSRWLockExclusive(&e->Object->Lock);
    if (e->Object->State.Lifecycle == AkStateRemoving ||
        e->Object->State.Lifecycle == AkStateClosed) {
        Release...; Release...; AkDiskUnpin(e);
        return AK_STATUS_DEVICE_BUSY;              /* 句柄有效，但拆除权在别处 */
    }
    e->Object->State.Lifecycle = AkStateRemoving;
    ReleaseSRWLockExclusive(&e->Object->Lock);
    ...  // 停 worker、REMOVE_DISK 重试、发事件
    AkDiskRetire(e);                                /* 新 lookup 立即 NOT_FOUND */
    ReleaseSRWLockShared(&e->Session->LifecycleLock);
    AkDiskUnpin(e);                                 /* 可能在这里回收对象 */
    return AK_STATUS_SUCCESS;
}
```

注意顺序：**先 lookup+pin，再拿 `LifecycleLock` 共享**。句柄是 id，lookup 不需要 session 有效，所以可以安全地先保活 entry；close 独占门内只做 retire/清扫，释放独占门之后再等 entry refs 归零，因此不会出现“remove 持 pin 等门、close 持门等 pin”的死锁。

### 3.4 会话级 `LifecycleLock`（替换 `TeardownLock`）

在 `struct AK_SESSION` 中把 `TeardownLock` 改成/新增：

```c
SRWLOCK LifecycleLock;   /* 共享：create、remove、notify、report
                            独占：RemoveAllDisks、Close、session destroy */
```

规则：

- `AkDiskCreate`：`AcquireSRWLockShared` 从“插入表/注册”之前一直持到 `*out_disk` 写入之后。
- `AkRemoveDisk`：先 `lookup+pin`（id 查表，不解引用），再 `AcquireSRWLockShared` 包住整个拆除；与 create/remove 并发，但与 sweep/close 互斥。
- `AkNotifyDiskDataChanged` / `AkReportStagingAdopted`：先 `lookup+pin`，再共享门。它们会发控制命令，close 应该等它们结束再发 REMOVE_ALL。
- `AkQueryDiskState/Stats/WaitState`：**不取** `LifecycleLock`，只 lookup+pin。保持“诊断不排在拆除后面”的承诺；对象由 pin 保活，session 由“close 在释放前等待所有 entry `Refs` 归零”保活。
- `AkRemoveAllDisks`：独占。先等已进入的 create/remove 结束，再快照并 teardown；期间新 create 阻塞在共享门上。返回后释放，允许后续 create。
- `AkClose` / `AkSessionDestroy`：置 Closing 后取独占门，停心跳、发 REMOVE_ALL、逐盘 teardown/retire；**释放独占门之后**再等 entry `Refs` 归零，最后释放 session（`AK_SESSION` 自身的生命周期见 5.2）。

锁顺序（按嵌套关系，从外到内）：

```text
Session.LifecycleLock
  -> handle bucket lock（retire 的短临界区）
  -> Session.Lock
  -> Disk.Lock
  -> Disk.WriteTrackLock
```

- `lookup+pin` 只持有 bucket 读锁，拿到 pin 后**先释放 bucket 锁**，再取 `LifecycleLock`；因此“bucket -> LifecycleLock”不是嵌套，不会与 retire 的 `LifecycleLock -> bucket` 形成环。
- 任何代码不得在持有 bucket 锁时进入 session/disk 锁或回调。
- `AkDiskRetire` 会从 session 链表摘除 entry，需要 `Session.Lock`；因为 sweep/remove 此时已持有 `LifecycleLock`，顺序仍是 `LifecycleLock -> bucket -> Session.Lock`。
- 查询只有 bucket，没有反向依赖。
- close 在独占门内只做“置 Closing + 发 REMOVE_ALL + retire 全部 entry”，**释放独占门之后**才等待 entry `Refs` 归零；这样 remove 可以持 pin 等门，不会与 close 互相等待。

### 3.5 创建 / 清扫 / 关闭的线性化

**Create**：

1. `AcquireSRWLockShared(&session->LifecycleLock)`。
2. 分配对象、`Refs=1`、插入全局表。
3. `AkSessionRegisterDisk` 插 session 链表（`session->Lock`），检查 `Lifecycle == Running`。
4. 启 worker / CREATE_DISK / event worker。
5. 置 Running，写 `*out_disk = Encode(id)`。
6. 释放共享门。

**RemoveAll**：

1. `AcquireSRWLockExclusive(&session->LifecycleLock)`。
2. 发 REMOVE_ALL（失败则释放并返回，链表保持）。
3. 在 `session->Lock` 下快照 entry 链表（此时 create 被共享门挡住，不会变）。
4. 对每个 entry：lookup+pin（或直接持有 entry）→ CAS Removing → teardown → retire → unpin。
5. 释放独占门。RemoveAll 不释放 session，所以不需要等所有外来 pin；滞后的 remove 会在拿到共享门后看到 `Retired` 并返回 `NOT_FOUND`。

**Close**：

1. 置 `session->State.Lifecycle = AkStateClosing`，`TransportReady = FALSE`（`session->Lock`）。
2. `AcquireSRWLockExclusive(&session->LifecycleLock)`；等所有已进入的 create/remove 完成。
3. 停心跳、join 信号线程、关提交线程（BackendRust 侧已有）。
4. 发 REMOVE_ALL、逐盘 teardown/retire。
5. **释放独占门**，然后等待所有 entry `Refs` 归零。
6. `AkFree(session)`。

注意第 5-6 步与 session 生命周期：在 `AK_SESSION*` 仍是裸指针的现状下，第 6 步无法证明“没有线程正阻塞在 `LifecycleLock` 上准备进入 create/remove”。一个在 close 之后才到达的 create/remove 会先碰 session 内存。当前 SDK 用“`AkClose` 不得与盘 API 并发”的宿主契约覆盖这一点（`AppKernel-SDK文档.md:297-299`）；若要把 close 也做成完全并发安全，需要把 `AK_SESSION` 也句柄化/引用计数化（见 5.2）。盘句柄表本身只保证“session 仍存活时”的盘 UAF 安全。

这样 B3 的“注册后仍被 create 使用”被消除：sweep 只有在拿到独占门后才看链表，而 create 在共享门内要么完整成功、要么失败注销；sweep 看到的每个 entry 都是完整对象。

### 3.6 句柄复用规则

- `AK_DISK_ID` 采用进程内单调递增 64 位计数器，**永不复用**。
- 这样旧句柄永远返回 `NOT_FOUND`，不会 ABA 到新盘。
- `Id` 耗尽（实际上不可能）返回 `AK_STATUS_INSUFFICIENT_RESOURCES`，不回绕。
- 32 位 ABI 无法把 64 位 id 放进指针；要么声明只支持 x64，要么使用“永不释放的小 handle slot 池 + generation”（见 5.3）。

### 3.7 回调 `disk_ctx` 的独立性

- `disk_ctx` 是宿主私有指针，AppKernel 只存储和原样回传（`lifecycle.c:154`, `event.c:173`, `batch.c:149`, `stage.c:48/97/112/124`, `batch.c:200`, `track.c:23` 等）。
- 它**不是** `AK_DISK*`，不进入句柄表，不参与 pin/refcount。
- `disk_ctx` 的生命周期仍由“worker join + 回调闸门”保证：
  - `AkDiskStopWorkers` 在释放对象前 join 所有 worker（`worker.c:365-415`）；
  - debug 超预算时先 `AkDiskBlockHostCallbacks` 并等 `HostCallbacksActive == 0`（`state.c:49-70`, `worker.c:389-404`）；
  - 归还类回调走 `MustRun`（`state.c:28-37`）。
- 新模型下，`AkRemoveDisk` 返回后可能仍有诊断 pin 让对象内存存活，但**不会再有后台线程或回调访问 `disk_ctx`**。宿主仍可按原契约在返回后释放 `disk_ctx`/media/staging。
- BackendRust 的 `disk_ctx = Arc::as_ptr(&runtime)`（`disks.rs:324`）依赖 runtime `Arc` 存活；`remove_disk_runtime` 在 FFI 期间持有该 `Arc`，回调闸门保证 FFI 返回后无回调。不要把 `disk_ctx` 改成句柄表里的条目，否则会破坏宿主的所有权。

### 3.8 修改后的 BUSY / NOT_FOUND 语义

| 场景 | 旧行为 | 新行为 |
|---|---|---|
| `NULL` 句柄 | `INVALID_PARAMETER` | `INVALID_PARAMETER` |
| 从未由 `AkCreateDisk` 返回的值 | 解引用崩溃/UB | `NOT_FOUND` |
| `AkRemoveDisk` 成功后再次 remove | UAF | `NOT_FOUND` |
| 两个 remove 并发，第一个在 Removing 中 | 第二个阻塞在 `TeardownLock`，之后 UAF | 第二个 pin 成功、看到 `Removing` → `DEVICE_BUSY` |
| sweep/close 已 retire 的盘上 remove | UAF | `NOT_FOUND` |
| remove 期间查询 State/Stats/WaitState | 可能 UAF | pin 成功 → 返回 `Removing` 状态；retire 后 → `NOT_FOUND` |
| 查询 `AkQueryDiskWaitState` 时 teardown 持盘锁 | `DEVICE_NOT_READY` | 保持 `DEVICE_NOT_READY`（try-lock），但不再有对象寿命问题 |
| 无效句柄上 Notify/Report | 解引用崩溃 | `NOT_FOUND` |
| create 在 session Closing 时 | `DEVICE_NOT_READY`（`session.c:794-797`） | 保持 `DEVICE_NOT_READY`；共享门保证不会和 sweep 交叉 |
| RemoveAll/Close 正在清扫时 create | 未定义/漏盘 | 阻塞在 `LifecycleLock`；Close 完成后 `DEVICE_NOT_READY`，RemoveAll 完成后可继续 |

`DEVICE_BUSY` 的新定义：**句柄有效且仍注册，但该盘的拆除所有权已被另一个线程持有（`State.Lifecycle == AkStateRemoving/Closed`）**。句柄一旦 retire，就不再用 BUSY，一律 `NOT_FOUND`。

### 3.9 为什么这能修掉 B1/B2/B3/B6

- B1：所有查询先 `AkDiskLookupPin`；retire 之后 lookup 返回 `NOT_FOUND`，不再对旧值取锁。`AkQueryDiskWaitState` 在整个读取期间持有 pin，放锁不再意味着对象可释放。
- B2：第二次 remove 先 `AkDiskLookupPin`，lookup 只用 id 做 hash，不解引用旧对象。如果第一次已经 retire，lookup 直接 `NOT_FOUND`；如果还没 retire，第二次拿到 pin 后等 `LifecycleLock` 共享门，进门后复查 `Retired`：第一次已完成则 `NOT_FOUND`，第一次仍在 `Removing` 则 `DEVICE_BUSY`。无论哪种都不会再碰已释放的 `disk->Lock`。
- B3：create 在 `LifecycleLock` 共享区内完成注册、worker、协议和 `out_disk`；sweep/close 必须拿独占门，看到的一定是完整对象。sweep 的链表快照也在独占门下，create 不能再改。
- B6：BackendRust 的门内读 session 已经修了旧指针；AppKernel 的 `LifecycleLock` 进一步保证 create 不会和 `AkRemoveAllDisks` 交叉。session 自身的生命周期仍需单独决策（5.2）。

---

## 4. 迁移图

### 4.1 公开 API / 结构变化

| 项目 | 是否变签名 | 变化 | 兼容性 |
|---|---|---|---|
| `AK_DISK` | 否 | 仍是 opaque 类型；值从对象指针变为 id 编码 | 源码/二进制兼容；禁止解引用（文档早已要求） |
| `AkCreateDisk` | 否 | `out_disk` 返回 id | 兼容；失败仍返回 NULL |
| `AkRemoveDisk` | 否 | 成功=句柄失效；重复=NOT_FOUND；进行中=BUSY | 行为变化，需版本号 |
| `AkQueryDiskState/Stats/WaitState` | 否 | 内部 lookup+pin；失效=NOT_FOUND | 行为变化 |
| `AkNotifyDiskDataChanged` | 否 | 内部 lookup+pin；失效=NOT_FOUND | 行为变化 |
| `AkReportStagingAdopted` | 否 | 内部 lookup+pin；失效=NOT_FOUND | 行为变化 |
| `AkClose` | 否 | 所有盘 entry retire 后才释放 session（或按 5.2 决策） | 行为变化 |
| `AkRemoveAllDisks` | 否 | 与 create/remove 通过 `LifecycleLock` 线性化 | 行为变化 |
| `AK_VERSION_BE` | 否 | 必须 bump（行为契约版本） | 驱动/宿主版本校验同步 |
| `AK_DISK_PARAMS/OPS/EVENT/STATE/STATS/WAIT_STATE` | 否 | 布局不变 | 完全兼容 |

**不新增公开导出**。方案 A 的所有 lookup/pin 都在 DLL 内部完成。

### 4.2 AppKernel 内部改动清单

1. 新增 `src/disk/handle/handle.c` / `handle.h`：
   - 全局 hash 表、bucket `SRWLOCK`、`AK_DISK_ENTRY`、`Refs`、`Retired`。
   - `AkDiskLookupPin` / `AkDiskUnpin` / `AkDiskRetire` / `AkDiskEncodeHandle` / `AkDiskDecodeHandle`。
   - session 链表操作（insert/unlink/snapshot）集中到这里，避免 create/sweep 各自遍历。
2. `struct AK_DISK` 改名为内部 `AK_DISK_OBJECT`（或保留名字但只内部使用）；公开 `AK_DISK*` 不再指向它。
3. `struct AK_SESSION`：
   - `TeardownLock` → `LifecycleLock`（共享 create/remove/notify/report，独占 sweep/close）。
   - `DiskListHead` 改为 `AK_DISK_ENTRY*`；`DiskCount` 由 entry 计数维护。
4. `AkDiskCreate`：
   - 分配对象、建 entry（`Refs=1`）、插表；
   - 持 `LifecycleLock` 共享；
   - 失败路径走 `AkDiskRetire` + `AkDiskUnpin`，不要直接 `AkFree`；
   - 返回 encode(id)。
5. `AkDiskRemove` / Notify / Report / Query：
   - 入口 `AkDiskLookupPin`；
   - 内部函数改为接收 `AK_DISK_OBJECT*` / `AK_DISK_ENTRY*`；
   - 出口 `AkDiskUnpin`。
6. `AkDiskDestroy`：
   - 只负责对象内部资源（worker、事件链表、StopEvent）；
   - `AkFree` 由 entry 的 refcount 归零触发；
   - 注销链表在 retire 阶段完成。
7. `AkSessionRemoveAllDisks` / `AkSessionClose` / `AkSessionDestroyLocked`：
   - 持 `LifecycleLock` 独占；
   - 用统一 snapshot/teardown/retire；
   - `AkSessionDestroyLocked` 不再裸遍历 `DiskListHead`。
8. `AkDiskQueryWaitState`：
   - pin 后读字段；去掉“未注册返回 NOT_FOUND”的锁窗口歧义；
   - 仍保持 try-lock 返回 `DEVICE_NOT_READY`。
9. 删除或收敛 `RegisteredInSession`：
   - 用 entry 是否仍在 session 链表/`Retired` 表示注册；
   - 若保留，读写统一在 `Session.Lock`。

### 4.3 BackendRust 改动清单

1. `appkernel.rs`：签名不变；注释改为“handle 是 opaque id，不是指针”。不需要新增 FFI。
2. `DiskLifecycleState`（`model.rs:20-33`）：
   - `handle: usize` 保留，但文档化为 id；
   - `creating/removing/removed` 保留，作为 BackendRust 本地状态；
   - 建议增加 `handle_retired: bool` 或在 remove 成功后只依赖 `removed`。
3. `try_create_managed_disk`（`disks.rs:222-366`）：
   - 保留 `create_gate` 和门内读 session（B6 修复）；
   - `AkCreateDisk` 返回值直接存 handle；
   - 若 AppKernel 已有 create/sweep 门，本地门仍保留用于 map/close 串行。
4. `remove_disk_runtime`（`disks.rs:497-592`）：
   - `NOT_FOUND` 视为“句柄已失效/已删除”，但仍必须执行本地 `release_disk_media`、`erase_disk_runtime_if_same`，不能直接返回；
   - `DEVICE_BUSY` 只在确认句柄仍有效时重试；建议把 `RemoveError::RemoveFailed` 细分为 `Busy` / `NotFound`；
   - `removed=true` 的提前返回要与 `release_disk_media` 的完成边界对齐（见 B8）。
5. `remove_all_managed_disks_internal`（`disks.rs:594-628`）：
   - `Err` 分支只在句柄仍可能有效时清 handle；`NOT_FOUND` 直接按已删除处理。
6. `notify_managed_disk_data_changed_with` / `report_managed_disk_staging_adopted`：
   - 保留 `removing` 检查（本地语义）；
   - 把 `NOT_FOUND` 映射为 `disk-handle-not-ready` / `AckLost`，不要重试。
7. 诊断（`diagnostics.rs:124-170`, `:220-275`）：
   - 可以保留 `handle != 0` 检查；
   - 不再需要为了安全而检查 `removing`；查询在 remove 中返回 `Removing` 状态，retire 后 `NOT_FOUND`；
   - 增加测试覆盖“remove 期间诊断不崩溃”。
8. `discard_all_disk_runtime_state`（`disks.rs:176-210`）：
   - `AkClose` 后所有 handle 已失效，清 handle 是防御性操作；
   - 与 `release_disk_media` 的并发需要按 B8 决策串行化。
9. `close_inner`（`lifecycle.rs:314-386`）：
   - 保留 `create_gate`；
   - 若 AppKernel 的 `AkClose` 改为等待 pin/entry，本地 `discard_all` 的顺序可简化。
10. 测试：更新 `tests.rs` 的 fake runtime / 假 FFI，使 `AkRemoveDisk` 可以返回 SUCCESS/BUSY/NOT_FOUND 三种，并补 B1/B2/B3 回归。

### 4.4 其他宿主

- `windows/Layer3AppKernelProbe`：不 deref 句柄，不需要改；`akQueryDiskStats` 在 remove 前调用，仍有效。
- `windows/rust-cli`、`windows/tauri-client`：通过 BackendRust，不直接持有 `AK_DISK*`；只需跟随 `RemoveError` 语义。
  - `windows/rust-cli/src/cli/test/mod.rs:794-798` 的 `is_retryable_remove` 应把 `NOT_FOUND` 视为“已删除”，不要再按 BUSY 重试。
- 未来 C/C++ 宿主：头文件注释明确“句柄值不可解引用、不可参与指针算术”。

### 4.5 ABI / 兼容性影响

- **二进制布局**：`AK_DISK*` 仍是指针宽度；`AK_*` 结构体不变；导出符号不变。因此二进制兼容（host 不需要重编），但行为契约变化，建议 bump `AK_VERSION_BE`，因为 `AkOpen` 会硬校验三组件版本（`AppKernel-SDK文档.md:120-127`）。
- **源码兼容**：所有现有调用点保持签名。
- **语义兼容**：
  - `AkRemoveDisk` 成功后再用同一句柄：从 UB 变为 `NOT_FOUND`；
  - 重复 remove：从 UB 变为 `BUSY`（拆除中）或 `NOT_FOUND`（已完成）；
  - 查询失效句柄：从 UB 变为 `NOT_FOUND`；
  - `AkClose` 的“返回即所有 `AK_DISK` 已释放”需要改写为“返回即所有句柄失效；对象内存可能在 pin 归还后回收”，或者选择严格等待（5.4）。
- **调试/诊断**：`AkQueryDiskWaitState` 不再要求调用方证明对象存活，但仍不参与恢复决策。

### 4.6 分阶段实现顺序（每步保持可编译）

**阶段 0：基线与回归测试**
- 在 C 侧增加并发测试入口（可扩展 `Layer3AppKernelProbe` 或新增 test harness）：
  - 查询与 remove 并发；
  - 两个 remove 并发；
  - create 与 RemoveAll/Close 并发。
- 这些测试在旧实现上预期崩溃/失败，作为重构验收。
- 当前工作区的 B6 回归测试（`tests.rs:307-361`）保留。

**阶段 1：句柄表 + id 编码（AppKernel 内部）**
- 新增 `handle.c/h`、entry、全局 hash、`LookupPin/Unpin/Retire`。
- `AkDiskCreate` 返回 encode(id)；`AkDiskRemove/Notify/Report/Query*` 入口 lookup+pin，内部函数改为 `AK_DISK_OBJECT*`。
- session 链表改为 entry；`DiskCount` 由 entry 维护。
- 此阶段先不加 `LifecycleLock` 的共享/独占语义（仍用 `TeardownLock`），但所有公开入口已经不会解引用失效句柄。
- 编译点：AppKernel 全部源文件、BackendRust build.rs 链接。

**阶段 2：查询与探针**
- `AkDiskQueryWaitState` 在整个读取期间持有 pin；`AkQueryDiskState/Stats` 同样。
- 删除“调用方保活”注释，改为 lookup 语义。
- 诊断路径不需要改就能安全。

**阶段 3：会话生命周期门**
- `TeardownLock` → `LifecycleLock`；create/remove/notify/report 共享，RemoveAll/Close/Destroy 独占。
- `AkSessionDestroyLocked` / `AkSessionRemoveAllDisks` 统一走 entry 快照；修 B3/B4/B10。
- `RegisteredInSession` 收敛到 entry 状态或统一锁。

**阶段 4：释放语义与版本**
- `AkDiskDestroy` 只释放对象资源；entry refcount 归零时 `AkFree`。
- `AkClose` 等所有 entry `Refs == 0`（或按 5.4 决策）。
- bump `AK_VERSION_BE`，更新 `AppKernel-SDK文档.md` / `AppKernel设计文档.md`。

**阶段 5：BackendRust**
- `remove_disk_runtime` 处理 `NOT_FOUND`/`BUSY`；`removed` 边界（B8）。
- 诊断测试、remove 三态测试。
- 更新 `BackendRust-SDK文档.md`。

**阶段 6：其他宿主与文档**
- rust-cli/tauri 错误映射。
- Layer3 probe 无需改，但加并发用例。
- `docs/protocols/driver-app/close-invariants.md` 记录用户态句柄/门。

### 4.7 必须调整的现有测试

| 测试 | 位置 | 调整 |
|---|---|---|
| `create_acquires_create_gate_before_reading_session` | `BackendRust/src/runtime/tests.rs:307` | 保留；B6 已修，继续防回归 |
| `create_disk_requires_open_session` | `tests.rs:287` | 保留；门内读 session 后仍应返回 `session-not-open` |
| `snapshot_reports_a_disk_that_is_still_creating` | `tests.rs:267` | 保留；`creating` 语义不变 |
| `remove_managed_disk_with_media_adopts_staged_records` | `tests.rs:525` | 假 `AkRemoveDisk` 返回 SUCCESS；确认 handle 清零/`removed` |
| `remove_missing_target_is_ok_none` | `tests.rs:599` | 保留 |
| `remove_disk_creating_returns_error` | `tests.rs:611` | 保留 |
| `remove_without_open_session_returns_error` | `tests.rs:630` | 保留 |
| `remove_returns_ok_none_when_media_was_already_adopted_away` | `tests.rs:641` | 保留；`NOT_FOUND` 也要走到同一 `Ok(None)` |
| `remove_all_treats_already_gone_disk_as_done` | `tests.rs:661` | 保留 |
| `remove_all_clears_handle_when_removal_fails` | `tests.rs:680` | 改为区分 `BUSY` 与 `NOT_FOUND`：`NOT_FOUND` 不保留 handle |
| `concurrent_removals_hand_out_media_exactly_once` | `tests.rs:704` | 保留；增加句柄表语义下的第二次 remove 返回 |
| `remove_waits_for_in_flight_media_copy_and_direct_writes` | `tests.rs:749` | 保留 |
| `concurrent_close_waits_for_owner_and_discards_once` | `tests.rs:806` | 保留；补 `AkClose` 等待 entry 的断言 |
| `notify_data_changed_*` | `tests.rs:877-1016` | 增加 `NOT_FOUND` 分支 |
| `settle_stop_pending_*` | `tests.rs:1084-1198` | 增加 report 收到 `NOT_FOUND` 的 AckLost 分支 |
| rust-cli `is_retryable_remove` | `windows/rust-cli/src/cli/test/mod.rs:794` | `NOT_FOUND` 归入“已删除”，不重试 |

### 4.8 必须同步更新的文档

- `windows/AppKernel/AppKernel-SDK文档.md`：§2 ABI、§6.2 `AkClose`、§7.2 `AkRemoveDisk`、§7.3/7.4、§7.5/7.6、§8 `disk_ctx`。
- `windows/AppKernel/AppKernel设计文档.md`：§4.1 句柄模型、§5.2 磁盘生命周期、§9 线程与并发。
- `windows/BackendRust/BackendRust-SDK文档.md`：§7.1 删除结果、§7.3 notify、handle 描述。
- `docs/protocols/driver-app/close-invariants.md`：§1 App 所有权、§3 `I5` 的用户态对应描述。
- `include/appkernel.h` 注释（`AkQueryDiskWaitState`、`AkRemoveDisk`、`AkCreateDisk`）。

---

## 5. 仍需人决策的开放项

1. **全局句柄表还是会话分组表**
   - 全局表：id 唯一、跨 session 失效简单、lookup 一把 bucket 锁；缺点是所有 session 共享 hash 锁（可用 256 bucket 分片）。
   - 会话表：锁竞争局部化，但 `AkRemoveDisk(handle)` 需要先由 handle 找到 session 表；句柄值必须携带 session 定位信息，session 销毁后的旧句柄仍要能返回 `NOT_FOUND`。
   - 倾向：全局分片表。需要确认诊断查询频率和锁竞争预算。

2. **`AK_SESSION` 是否也句柄化**
   - 现状：`AkClose` 后任何并发调用都是 UAF；新模型只保证“session 存活期间”的盘句柄安全。
   - 若要求 `AkClose` 与任意并发盘调用都安全，需要把 `AK_SESSION*` 也改成 id + 全局 session 表 + refcount（或至少让每个盘 entry 持有 session 引用，close 等 entry 清零）。
   - 这是一个独立的 ABI/实现决策；本审计建议先做盘句柄表，再评估 session 表。

3. **32 位支持**
   - 64 位单调 id 无法放进 32 位指针。选项：
     - 明确 `AK_DISK` 重构只支持 x64；
     - 32 位使用“小 handle slot 池 + generation”，slot 永不释放或按代际校验；
     - 32 位使用 32 位 id + 回绕检测（长期运行有 ABA 风险）。
   - 需要确认产品是否仍要求 Win32/x86。

4. **`AkRemoveDisk` 是否严格等到最后一个 pin 归还才返回**
   - 严格等待：语义最接近“返回即对象已释放”，但一个正在执行 `AkQueryDiskState` 的线程会拖延 remove；如果该线程被宿主挂起，remove 会无限等待。
   - 延迟回收：remove 返回时句柄已失效，对象内存在最后一个 pin 归还后释放；宿主看不到差别，回调/`disk_ctx` 已停止。
   - 倾向：延迟回收；`AkClose` 再等所有 entry 清零。需要确认。

5. **`AkClose` 的等待语义**
   - 是否允许 `AkClose` 等到所有 in-flight 盘调用/pin 结束？这会改变“close 可能硬挂”的既有语义（与 `close-invariants.md` 的 release 硬挂一致），但等待对象从 worker 扩大到公开 API 调用。
   - 若不允许，必须保留“不得并发调用”的宿主契约，并在文档中明确 session 生命周期不由 AppKernel 保活。

6. **BUSY 与 NOT_FOUND 的边界**
   - 拆除中（Removing）返回 BUSY；sweep 已 retire 返回 NOT_FOUND。
   - 但“session 正在 Close、盘尚未 retire”这一段：remove 可能阻塞在 `LifecycleLock`，close 完成后得到 NOT_FOUND；是否希望立即返回 `DEVICE_NOT_READY` 而不是等待？需要定夺。
   - 这会影响上层重试策略（rust-cli `is_retryable_remove`）。

7. **BackendRust `removed` 提前返回（B8）**
   - 是否让 close 的 `remove_all` 等待真正完成 `release_disk_media` 的调用者，而不是看到 `removed` 就返回？
   - 当前可能导致 close 的 `discard_all_disk_runtime_state` 与 remove 的 adopt/discard 并发，属于数据丢失/所有权错乱风险，不是 UAF。需要决定是否在本次重构一并修。

8. **版本号**
   - 行为契约变化应 bump `AK_VERSION_BE`；具体版本号（例如 `0.1.3.0`）需要人工确定，并同步 `windows/shared/yumedisk_proto.h`、KMDF/SCSI 版本校验。

9. **是否保留 `RegisteredInSession`**
   - 可以完全由 entry 的 `Retired`/session 链表成员关系替代；也可以保留字段但统一到 `Session.Lock`。
   - 影响诊断（`AkQueryDiskWaitState` 的 NOT_FOUND 判定）和迁移工作量。

10. **诊断查询是否仍要求“只对注册句柄调用”**
    - 方案 A 下可以安全地对任何句柄调用；但为了保持“诊断不参与恢复”的语义，文档可以继续建议只对已注册盘查询，同时保证无效句柄返回 `NOT_FOUND` 而不是崩溃。需要定稿措辞。

---

## 附录 A：`AK_DISK*` 关键出现点速查

```text
AppKernel 公开/内部：
  include/appkernel.h:21,342-379
  src/appkernel.c:113-169
  src/common/internal.h:34-39,43-62,59,64-134,132-133
  src/disk/disk.h:5-41
  src/disk/lifecycle/lifecycle.c:11,19,34,55,58,68,91,98,113-239,271-359,361-428,430-525
  src/disk/state/state.c:8-70,74-157,179-190,232-316,396-453
  src/disk/event/event.c:66-113,115-180,181-284
  src/disk/worker/worker.c:31-75,77-114,134-208,353-493
  src/disk/read/batch/batch.c:5-32,104-167,223-244,259-336,340-527,533-636
  src/disk/read/worker/worker.c:34-277
  src/disk/write/worker/worker.c:32-306
  src/disk/write/slot/stage.c:5-22,33-50,52-143
  src/disk/write/slot/batch.c:91-165,171-202,204-221,223-336
  src/disk/write/slot/finalize.c:5-105
  src/disk/write/track/track.c:5-35,37-233
  src/disk/write/slot/tuning.c:8-112
  src/session/session.c:221-292,533-684,781-876

BackendRust：
  src/appkernel.rs:63-66,309-329
  src/runtime/model.rs:20-33,59-96,143-170
  src/runtime/disks.rs:130-174,176-210,222-366,392-409,461-592,594-628,647-706,756-837,1142-1174
  src/runtime/callbacks.rs:32-451
  src/runtime/diagnostics.rs:124-170,220-275
  src/runtime/lifecycle.rs:62-247,292-386
  src/runtime/dispatch.rs:158-272

文档/宿主：
  AppKernel-SDK文档.md:86,289-300,505-647,649-702,703-778,780-862,864-960
  AppKernel设计文档.md:117-125,199-210,300-323
  docs/protocols/driver-app/close-invariants.md:12-17,48
  BackendRust-SDK文档.md:237,283-307,356-378
  windows/Layer3AppKernelProbe/Layer3AppKernelProbe.cpp:29-34,61,585,595,622,664
  windows/rust-cli/src/cli/test/mod.rs:794-798
```
