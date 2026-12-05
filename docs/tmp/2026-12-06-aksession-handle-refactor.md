# AK_SESSION 句柄/引用计数重构审计

- 日期：2026-12-06
- 范围：`windows/AppKernel`（`include/appkernel.h`、`src/session/**`、`src/disk/**`、`src/event/**`、`src/common/internal.h`、构建脚本）、`windows/BackendRust`（FFI 与 runtime）、`windows/rust-cli`、`windows/tauri-client`、`windows/Layer3AppKernelProbe`，以及定义 `AK_SESSION*` 契约的文档。
- 方法：只读审计，未修改任何源码/测试/既有文档，未运行构建或测试。
- 目标：把会话句柄从“裸对象指针”迁移到“全局分片句柄表 + 引用计数/pin + retire”，并把 `AkClose` 改造成“retire 会话、等所有外部 pin 与盘 entry 引用归零、再销毁资源”的确定收口；为后续统一实施列出每个触碰点、锁约束、决策与阶段。
- 参照模板：`docs/tmp/2026-12-06-akdisk-handle-refactor.md`。盘侧已经落地的对象模型、锁顺序、错误码语义以该文档为准；会话侧与其冲突时以本文档为准（见 §10）。
- **审计快照说明**：审计期间另一个代理正在并发修改 `session.c` / `session.h` / `common/internal.h` / `disk/**`，工作区处于中间状态。本文档不按行号定位，按文件、函数名、结构体成员名描述。快照时间约为 2026-12-05 09:24（HEAD `f572e8cc` 之上的未提交改动）；文中“现状（快照）”只代表当时看到的状态，接手时必须重新核对。§9 专门记录“在飞改动”。

---

## 0. 结论摘要

1. 会话对象当前（基线）是裸堆指针，`AkClose` 直接 `AkFree(session)`。所有“close 之后不得再用 session”的承诺都靠宿主守约；AppKernel 没有任何失效检测。工作区已经写出会话句柄表的雏形：`AK_SESSION*` 变成 `(id << 2) | 0b10` 的编码值、`AK_SESSION_ENTRY` 持有 `Refs/Retired`、`AkSessionOpen` 最后一步才把会话发布进表、`AkClose` 在独占 `LifecycleLock` 内 sweep/retire 会话 entry，然后在门外等 `Refs` 降到 1 再销毁资源并释放。
2. 会话句柄化的核心不是“换一个整数”，而是三件事同时成立：
   - 所有公开入口先 `lookup + pin`，retire 之后一律 `NOT_FOUND`，从不解引用旧值；
   - 会话对象在还有任何外部 pin、任何盘 entry、任何盘查询 pin 时不能被释放；
   - `AkClose` 的 destroy/free 必须发生在所有 pin 归还之后，且不能持 `LifecycleLock` 等 pin（否则与“remove 持 pin 等门”形成死锁）。
3. 工作区雏形已经覆盖了大部分入口，但仍有明确的半成品与缺口：
   - `windows/BackendRust/build.rs` 没有加入 `src/disk/handle/handle.c` 和 `src/session/session_handle.c`，BackendRust 的 C 编译/链接会缺符号。
   - `session.h` 里仍有一组只接受裸 `AK_SESSION*` 的内部函数（transport 快照、tx id、注册/注销、队列 push）。它们目前靠“调用方已经持有会话引用”这一隐含契约活着，没有类型上的保护。
   - 文档互相矛盾：`AppKernel设计文档.md` 仍写 “`AK_SESSION*` 仍是裸指针，本轮没有句柄化”，`AppKernel-SDK文档.md` §6.2 仍写 “`AkClose` 不得与 `AkCreateDisk` 并发”。按当前实现，这两条都已不成立（见 §6、§8）。
   - 会话关闭没有自己的等待探针；release 构建下 `AkClose` 至少有三处无界等待（heartbeat join、REMOVE_ALL 重试、pin 排空），YDDR 的 `appkernel-disk-wait` 预算探针完全看不到它们。
4. 推荐对象模型（与盘侧一致）：
   - `AK_SESSION*` 只承载 64 位单调 id + 低两位标签 `0b10`（盘为 `0b01`），永不复用，`NULL`/0 无效；
   - 全局 256 桶句柄表（与盘表分开，机制同构），bucket 锁只包住查表/增删；
   - `AK_SESSION_ENTRY.Refs = 句柄表 1 份 + 每次 lookup pin + 每个盘 entry 的 1 份`；
   - `AkClose` 是唯一 close owner：独占 `LifecycleLock`，置 Closing/关 transport、停心跳、REMOVE_ALL、逐盘 teardown+retire、retire 会话 entry；**释放独占门之后**等 `Refs == 1`，再销毁队列/transport 并释放对象与 entry；
   - 非 owner 的并发 `AkClose` 目前只归还 pin 并返回。是否要求它也等到销毁完成，见决策 D3。
5. x64-only：64 位 id 无法塞进 32 位指针，两个 handle 模块都已有编译期断言。`AK_VERSION_BE` 按当前指令**不动**，但必须在文档里记录“行为契约变化”这一事实，见决策 D12。

---

## 1. 穷举清单

写法约定：

- “现状”指审计快照时的代码（含在飞改动）。若某处工作区已经改成句柄语义，会直接写“已改为”，并指出剩余缺口。
- “句柄化后”指接手后必须达到的最终语义，不要求与快照逐字一致。
- 风险等级按“不修就会 UAF / 死锁 / 契约不可兑现”为高，按“语义不清、可观测性差”为中，按“纯整理/文档”为低。

### 1.1 AppKernel 对象、存储与内部约定

### [S1] `AK_SESSION` 对象本身
- 位置：`windows/AppKernel/src/common/internal.h`，`struct AK_SESSION`
- 现状：会话对象持有 `OpenParams`、`State`、`Stats`、response/notice 两条队列、`Lock`、`LifecycleLock`、`ControlFile`、`StopEvent`、`HeartbeatThread`、KMDF/SCSI 版本信息、以 `AK_DISK_ENTRY*` 为节点的盘链表、`NextDiskRuntimeId`、`NextTxId`、`PinLock`、`PinDrainCondition`。由 `AkSessionOpen` 分配，基线里由 `AkClose` 直接 `AkFree`。
- 句柄化后：对象只能由 entry 间接访问；所有字段的锁归属固定下来：`Lock` 保护 State/Stats/队列/transport 字段，`LifecycleLock` 保护“对象是否还允许创建/拆除/清扫”，`PinLock` 是叶子锁，只保护 entry 引用计数递减与 close 等待。对象释放必须由 close owner 在引用排空后执行，其他路径一律不得 `AkFree(session)`。
- 风险：高。字段多、锁多，任何“顺手读一下 session”的路径都可能绕过 pin；`PinLock` 一旦被用于保护非计数状态就会引入锁序问题。

### [S2] `AK_SESSION_ENTRY` 与引用计数
- 位置：工作区新增 `windows/AppKernel/src/session/session_handle.h`（实现 `session_handle.c`）
- 现状（快照）：`AK_SESSION_ENTRY { Id, Object, Refs, Retired, HashNext }`。`Refs` 语义为“句柄表自身 1 份 + 每次 `AkSessionLookupPin` + 每个盘 entry 的 1 份”。`AkSessionReleaseEntry` 只在 `PinLock` 内递减并唤醒 close，不负责释放；最终 `AkFree(session)` / `AkFree(entry)` 由 `AkClose` 完成。
- 句柄化后：保持这个分工，但必须把三条不变量写进头文件并加 debug 断言：① `Refs >= 1` 恒成立；② 只有 `AkClose` owner 在 `Refs == 1` 后释放；③ `AkSessionAddRef` 只能发生在持有 `LifecycleLock` 共享门期间（当前唯一调用点是盘 entry 创建）。
- 风险：高。整个方案的安全性等于引用计数账本的正确性；漏减会永久泄漏并卡死 `AkClose`，多减会在 pin 仍在使用时释放 session。

### [S3] 会话句柄表与 id 编码
- 位置：工作区新增 `windows/AppKernel/src/session/session_handle.c`（256 桶、`INIT_ONCE`、`InterlockedIncrement64` 单调 id）
- 现状（快照）：独立于盘句柄表的全局 256 桶 hash；会话标签 `0b10`，盘标签 `0b01`；`AkSessionDecodeHandle` 对标签不匹配返回 0，lookup 得到 `NOT_FOUND`。id 从 1 开始，耗尽返回 `INSUFFICIENT_RESOURCES` 不回绕。
- 句柄化后：保留独立表（决策 D1），但要求与盘表共享同一套实现约定：桶数一致、init-once 一致、retire 与 lookup 的线性化点一致、值不可解引用、x64 编译期断言。需要在 CI 或代码审查里保证两个模块不会被改成不同桶数。
- 风险：中。两套表分开本身安全；真正的风险是构建脚本漏文件、标签/位移不一致、以及未来有人把 id 当指针做算术。

### [S4] 会话句柄的编码与 0 值
- 位置：`session_handle.c` 的 `AkSessionHandleFromEntry` / `AkSessionDecodeHandle` / `AkSessionAllocateId`
- 现状（快照）：`handle = (Id << 2) | 2`；`Id == 0` 保留为无效；`NULL` 在公开入口返回 `INVALID_PARAMETER`，非零但解码失败返回 `NOT_FOUND`。
- 句柄化后：固定“0 永远不是合法句柄”；`AkOpen` 成功必然返回非零；宿主不得把句柄当指针、按大小比较或打印后回填。编码位宽检查保留。
- 风险：低。语义清楚，主要靠文档约速。

### [S5] 盘 entry 对会话的引用
- 位置：`windows/AppKernel/src/disk/handle/handle.h` 的 `AK_DISK_ENTRY.Session` / `.SessionEntry`，以及 `disk/handle/handle.c` 的 `AkDiskHandleCreate` / `AkDiskFreeEntry`
- 现状（快照）：`AkDiskHandleCreate` 在持有会话 `LifecycleLock` 共享门时 `AkSessionAddRef`；盘 entry 最后一个 unpin 释放对象和 entry 之后才 `AkSessionReleaseEntry`。这保证“只要还有盘句柄或盘查询 pin，会话对象就活着”。
- 句柄化后：保留，并把两条顺序写成硬约束：① 建盘必须先 `lookup+pin` 会话，再在共享门内创建盘 entry；② 盘 entry 只能在对象、worker、事件链表都已经 teardown 之后释放，释放时才归还会话引用。
- 风险：高。这是“会话不会先于盘消失”的唯一凭据；提前归还会话引用会让 close 在盘 worker 还在跑时销毁 transport/队列。

### [S6] `disk->Session` 内部反向指针
- 位置：`struct AK_DISK.Session`（`common/internal.h`），写入点 `AkDiskCreate`（`disk/lifecycle/lifecycle.c`）
- 现状：建盘时把已 pin 的会话对象直接存进盘对象；worker、event、batch、track、state 都通过 `disk->Session` 取 transport、tx id、response 队列。基线假设“会话活得比盘久”，没有引用计数支撑。
- 句柄化后：保留这个内部反向指针，但把它定义成“只有持有该盘 pin 或盘 entry 生命周期所有权时可用”的弱引用；它永远不对外暴露，也不能用来做 lookup。任何脱离盘 pin 的异步路径（未来新增线程、延迟回调）都必须先额外持有会话引用。
- 风险：高。当前所有 worker 路径都靠“teardown 先 join 再释放盘 entry”保证安全；一旦有路径在 retire 之后还读 `disk->Session`，就是 UAF。

### [S7] 会话盘链表（entry 链表）
- 位置：`struct AK_SESSION.DiskListHead`、`AK_DISK_ENTRY.SessionNext`；操作函数 `AkSessionRegisterDiskEntry` / `AkSessionUnregisterDiskEntry` / `AkSessionSweepDisksLocked`（`session/session.c`）
- 现状（快照）：节点从 `AK_DISK*` 改成 `AK_DISK_ENTRY*`；注册/注销在 `session->Lock` 下改链表和 `DiskCount`；sweep 在 `LifecycleLock` 独占门内遍历，先保存 `SessionNext` 再 teardown/retire。基线里的 `AK_DISK.RegisteredInSession` / `AK_DISK.SessionNext` 已删除。
- 句柄化后：保留 entry 链表；补三条约束：① 任何链表修改都必须持有 `session->Lock`；② 任何“遍历整条链表并 teardown”的路径必须持有 `LifecycleLock` 独占门；③ 节点在被 unlink 之前不能释放，`AkDiskFreeEntry` 只能从 `AkDiskUnpin` 或 `AkDiskRetireEntry` 的计数归零分支进入。
- 风险：中。结构本身正确；风险在于未来新增的清扫路径绕过独占门，重现基线里 create/sweep 的链表数据竞争。

### [S8] 裸 `AK_SESSION*` 的内部 API 集合
- 位置：`src/session/session.h`（`AkSessionAcquireTransport`、`AkSessionIsTransportAvailable`、`AkSessionAllocateTxId`、`AkSessionRegisterDiskEntry`、`AkSessionUnregisterDiskEntry`），`src/event/event.h`（`AkResponseQueuePush`、`AkSessionNoticeQueuePush`、`AkSessionNoticeQueuePushBroken`），`src/disk/state/state.c`（`AkDiskRecordCommandFailure/ProtocolFailure` 直接写 `disk->Session`）
- 现状：这些函数都接收裸 `AK_SESSION*` 并直接解引用，没有 lookup；安全性由调用方隐含持有会话 pin/盘 entry 引用保证，但头文件没有写清楚。
- 句柄化后：两条路线二选一（决策 D6）：① 保留签名，但在头文件里明确“参数必须是已 pin 的会话对象，不是宿主句柄”，并在 debug 下断言 `entry->Refs > 1` 不可得时至少 assert 非空；② 把首参改成 `AK_SESSION_ENTRY*` 或 `AK_SESSION_OBJECT*`，从类型上杜绝把宿主 handle 传进来。推荐 ②，改动集中在内部头文件与调用点，不扩 ABI。
- 风险：高。现在任何新调用者只要把 `AK_SESSION*` 直接传给这些函数，就是把 id 当指针解引用，编译器不会拦。

### [S9] sweep / destroy 辅助函数
- 位置：`session.c` 的 `AkSessionSweepDisksLocked`、`AkSessionDestroyLocked`、`AkSessionDestroy`
- 现状（快照）：`SweepDisksLocked` 只在持有 `LifecycleLock` 独占门时调用，遍历 entry 链表、对每个 entry `AkDiskTeardownEntry` + `AkDiskRetireEntry`；`DestroyLocked` 只关 heartbeat/StopEvent/队列/ControlFile；`AkSessionDestroy` 是 `AkSessionOpen` 失败路径，拿独占门、停心跳、sweep（此时应为空）、destroy、直接 `AkFree`。
- 句柄化后：明确“destroy 不等于 free”：`DestroyLocked` 只能在没有外部 pin 时调用；`SweepDisksLocked` 必须在独占门内，且必须在 retire 会话 entry 之前完成；open 失败路径的 `AkSessionDestroy` 仅可用于“会话尚未发布进句柄表、不可能有 pin”的前提，并加注释/断言。
- 风险：中。当前调用顺序正确，但函数名容易让后来者把 `Destroy` 当成可复用的 teardown 入口。

### [S10] 日志回调与 `LogCtx` 生命周期
- 位置：`AkSessionLog`（`session.c`），读取 `session->OpenParams.LogFn/LogCtx`；心跳线程、`AkSessionSetBroken`、close 日志都会调用
- 现状：宿主传入的 `LogCtx` 没有显式生命周期契约；close 在 sweep 之后、`AkFree` 之前还会打日志。
- 句柄化后：文档明确 `LogCtx` 必须存活到 close owner 的 `AkClose` 返回；非 owner 的并发 `AkClose` 提前返回不能作为“日志上下文可以释放”的信号；心跳线程在 destroy 前必须已 join。
- 风险：中。典型宿主（BackendRust）的 LogCtx 是 `Arc<Inner>`，close 期间不会释放，但这是隐含约定。

### 1.2 公开 ABI（`include/appkernel.h`）

### [A1] `typedef struct AK_SESSION AK_SESSION;`
- 位置：`include/appkernel.h`
- 现状（快照）：注释已经改成“值是实现内部的 64 位 id 编码，不是可解引用指针；AkClose 之后任何 session API 返回 NOT_FOUND；NULL 返回 INVALID_PARAMETER；当前只支持 x64”。
- 句柄化后：保留该注释；补一句“句柄失效后 `AkClose` 幂等返回”，并明确“宿主不得用句柄数值做业务判断”。不需要新增 typedef/导出。
- 风险：低。属于文档契约，但它是所有宿主行为的前提。

### [A2] `AkOpen`
- 位置：`include/appkernel.h`、`src/session/session.c` 的 `AkSessionOpen`
- 现状（快照）：校验参数 → 分配/初始化 → 建 response/notice 队列 → 打开控制设备 → 查 KMDF/SCSI 版本并硬校验 → 查 session id → 建 StopEvent/首次 heartbeat/心跳线程 → 置 Running → 最后 `AkSessionHandleCreate` 并写 `*out_session`。任一步失败都走 `AkSessionDestroy` 并返回失败，`*out_session` 保持 NULL。
- 句柄化后：保持“资源全部就绪后才发布句柄”的次序；失败返回码约定：参数错 `INVALID_PARAMETER`、版本不匹配 `NOT_SUPPORTED`、资源不足 `INSUFFICIENT_RESOURCES`、设备/协议错误按现有映射。新增：id 分配失败不得留下任何 entry；心跳线程已启动但发布失败时必须先停/join 再销毁。
- 风险：中。发布顺序正确是句柄安全的前提；如果把 `AkSessionHandleCreate` 提前到心跳/版本校验之前，宿主可能拿到一个随后失败的句柄。

### [A3] `AkClose`
- 位置：`include/appkernel.h`、`src/session/session.c` 的 `AkSessionClose`
- 现状（快照）：`lookup+pin`（失效直接返回，幂等）→ 独占 `LifecycleLock` → 若已 Closing/Closed 则归还 pin 返回 → 置 Closing → 停心跳 → REMOVE_ALL 重试 → 置 TransportReady/HeartbeatRunning FALSE、Lifecycle Closed → 唤醒 response/notice 等待者 → sweep 所有盘（teardown+retire）→ retire 会话 entry → 再唤醒一次 → 释放独占门 → 等 `Refs == 1` → `AkSessionDestroyLocked` → `AkFree(session)` / `AkFree(entry)`。
- 句柄化后：保留这个骨架。必须定夺的语义：① 非 owner 并发 close 是否也要等到销毁完成（D3）；② `Lifecycle = Closed` 应该在 sweep 之前还是之后（D8）；③ close 期间新到达的 session/disk 请求各自返回什么（D4）。另外必须明确：owner 在释放独占门后等 pin 时**不能**再持有任何 bucket 锁或 `session->Lock`。
- 风险：高。close 是唯一会释放 session 的路径；任何顺序错误都会让“已返回的 close”与仍在跑的调用共存。

### [A4] `AkRemoveAllDisks`
- 位置：`include/appkernel.h`、`session.c` 的 `AkSessionRemoveAllDisks` / `AkSessionRemoveAllDisksObject`
- 现状（快照）：`lookup+pin` → 独占 `LifecycleLock` → transport 不可用返回 `DEVICE_NOT_READY` → REMOVE_ALL 重试（成功/NOT_FOUND 收口）→ 失败则保持链表并返回错误 → 成功则逐盘 teardown+retire → 释放门、归还 pin。不释放 session。
- 句柄化后：保留。要求：被挡住的新 create 在 RemoveAll 返回后可以继续建盘（会话仍 Running）；被挡住的单盘 remove 拿到共享门后看到 entry 已 retire，返回 `NOT_FOUND`；RemoveAll 与 `AkClose` 之间靠独占门串行，close 后到达的 RemoveAll 因 transport 关闭返回 `DEVICE_NOT_READY`（决策 D9：是否改为 `NOT_FOUND`）。
- 风险：中。主要风险是 REMOVE_ALL 重试无界占用独占门，让 close 和所有 create/remove 排在后面。

### [A5] `AkQuerySessionState` / `AkQuerySessionStats`
- 位置：`session.c`
- 现状（快照）：`lookup+pin` → 在 `session->Lock` 共享下拷贝 State/Stats → 归还 pin；失效返回 `NOT_FOUND`；close 进行中但 entry 尚未 retire 时可以读到 Closing/Closed。
- 句柄化后：保持。建议在文档里写清：这两个入口不取 `LifecycleLock`，因此不会被卡住的 close/sweep 挡住；它们看到的是某一瞬间的快照，`DiskCount` 与 `Lifecycle` 可能来自不同阶段。
- 风险：低。

### [A6] `AkWaitResponse` / `AkPollResponse`
- 位置：`src/event/event.c`
- 现状（快照）：`lookup+pin` → 在 `session->Lock` 共享下取出 `ResponseQueue.WaitEvent` → 阻塞/非阻塞 → 出队 → 归还 pin。close 会在 sweep 前和 retire 前各 `SetEvent` 一次，保证等待者醒来归还 pin；队列在 pin 排空后才销毁。
- 句柄化后：保持。需要定夺：失效句柄返回 `NOT_FOUND`（推荐）还是 `NO_MORE_ENTRIES`；`AkClose` 关闭 transport 后，等待者被唤醒应返回 `NOT_FOUND` 或空队列结果，宿主消费线程据此退出。必须保证 `WaitEvent` 句柄在 pin 期间不被 `CloseHandle`。
- 风险：高。基线里 close 先销毁队列再让等待线程归还，是确定的 UAF；当前实现靠 pin 排空修正，任何“提前 Destroy 队列”的改动都会复现。

### [A7] `AkWaitSessionNotice` / `AkPollSessionNotice`
- 位置：`src/event/event.c`
- 现状（快照）：与 A6 同构，只是队列换成 `SessionNoticeQueue`；`Broken` 通知由 `AkSessionNoticeQueuePushBroken` 去重入队。
- 句柄化后：同 A6。`Broken` 的语义保持不变：只表示当前会话失效，不保证每笔未决写都有最终 response。
- 风险：高。同 A6。

### [A8] `AkCreateDisk` 的会话入参
- 位置：`include/appkernel.h`、`src/disk/lifecycle/lifecycle.c` 的 `AkDiskCreate`
- 现状（快照）：`AkSessionLookupPin` 会话句柄 → 分配盘对象 → `disk->Session = session` → 共享 `LifecycleLock` → 取 transport → `AkDiskHandleCreate`（盘 entry + `AkSessionAddRef`）→ 注册进会话链表 → 启 worker → CREATE_DISK → Online 事件 → `*out_disk` → 释放共享门、归还会话 pin。失败路径 `AkDiskAbortCreate` 释放盘资源、retire entry 或 free 对象、释放门和会话 pin。
- 句柄化后：保留。新增要求：失败路径必须保证“要么 entry 已 retire，要么对象从未发布”，不能留下可 lookup 的半成品；`AkSessionAcquireTransport` 必须在共享门内调用；`*out_disk` 写入必须在释放共享门之前。close 与 create 的并发安全性见 §5.4。
- 风险：高。建盘是会话与盘两套句柄表的交汇点，任何顺序错误都会让 close 在 create 中途 sweep。

### [A9] 错误码语义矩阵
- 位置：`include/appkernel.h`、`session.c`、`lifecycle.c`、`event.c`
- 现状（快照）：
  - `NULL` 句柄：`AK_STATUS_INVALID_PARAMETER`；
  - 未知 id / 已 retire / 错类型（把盘句柄传给 session API 或反之）：`AK_STATUS_NOT_FOUND`；
  - 会话 Closing/Closed 导致 transport 不可用：create/remove/notify/report/RemoveAll 的 `AK_STATUS_DEVICE_NOT_READY`；
  - 两个 remove 并发且第一个正在拆除：第二个 `AK_STATUS_DEVICE_BUSY`；第一个已完成则 `NOT_FOUND`；
  - `AkClose` 返回 void，失效/重复调用幂等返回；
  - `AkQueryDiskWaitState` try-lock 失败仍为 `DEVICE_NOT_READY`。
- 句柄化后：把这张矩阵写进 SDK 文档与头文件；新增“会话句柄失效后各入口返回什么”的逐项表（见 §6.1）。特别要区分 `DEVICE_BUSY`（句柄有效、拆除权在别处）与 `NOT_FOUND`（句柄已 retire）。
- 风险：中。上层重试策略完全依赖这张表；rust-cli 的 `is_retryable_remove` 已经暴露了“把 NOT_FOUND 当可重试”的风险。

### [A10] ABI、版本与 32 位
- 位置：`include/appkernel.h`、`windows/shared/yumedisk_proto.h`
- 现状：`AK_SESSION*` 仍是指针宽度，导出符号与结构体布局不变；`AK_VERSION_BE` 当前为 `0x00010201`；工作区注释已声明 x64-only。
- 句柄化后：不新增公开导出、不改结构体布局；x64 编译期断言保留在 `session_handle.c`/`handle.c`；`AK_VERSION_BE` 按当前指令不动（决策 D12）。SDK 文档里“本次行为变化应当 bump 版本”的段落必须改成“暂不 bump，按发布决定统一处理”，否则文档与约束冲突。
- 风险：中。二进制兼容没问题；风险在“行为契约变了但版本没变”，旧宿主可能继续用旧假设。

### 1.3 会话打开、关闭、清扫内部

### [L1] `AkSessionOpen` 初始化顺序
- 位置：`session.c` 的 `AkSessionOpen`
- 现状：分配后一次性初始化锁、队列容量字段、链表、id 计数器、State；然后依次初始化队列、打开设备、查版本、查 session id、建事件/心跳线程、置 Running、发布句柄。
- 句柄化后：保持顺序；把“哪些字段在发布前必须就绪”列成清单（Lock/LifecycleLock/PinLock/CV/队列/StopEvent/HeartbeatThread/State.SessionId/TransportReady/Running）。
- 风险：中。初始化不完整就发布会让首次 `AkQuerySessionState` 或 close 读到垃圾。

### [L2] `AkOpen` 失败路径
- 位置：`session.c` 的 `AkSessionDestroy` 及各失败分支
- 现状：失败时调用 `AkSessionDestroy(session)`：拿 `LifecycleLock` 独占、停心跳、sweep（正常为空）、destroy 队列/transport、释放对象。此时会话尚未发布进句柄表，不可能有外部 pin。
- 句柄化后：把这个前提写成断言/注释；禁止把 `AkSessionDestroy` 用在已发布会话上。对“StopEvent/心跳线程已建立后的失败”要保证 `AkSessionStopHeartbeat` 能处理半初始化状态（StopEvent 非空、线程为空）。
- 风险：中。误用会绕过引用计数直接释放。

### [L3] 会话发布点
- 位置：`AkSessionOpen` 末尾的 `AkSessionHandleCreate` + `AkSessionHandleFromEntry`
- 现状（快照）：发布是最后一步；成功后立即返回编码句柄。
- 句柄化后：保持；`AkSessionHandleCreate` 失败要保证不留下 entry；`*out_session` 只在成功后写入。
- 风险：中。

### [L4] `AkClose` 的 lookup 与重复 close
- 位置：`session.c` 的 `AkSessionClose`
- 现状（快照）：先 `AkSessionLookupPin`；失败（已 retire）直接返回；成功后在独占门内检查 Lifecycle，若已 Closing/Closed 则归还 pin 返回。
- 句柄化后：定夺 D3。若保持现状，文档必须明确“非 owner 的 `AkClose` 可能在真正销毁前返回”；若要求所有调用者都等到销毁完成，需要额外的“close 完成”同步对象（不能靠 entry 本身，因为 entry 会被释放）。
- 风险：高。宿主把“close 返回”误当成“资源已释放”是常见假设。

### [L5] `Lifecycle` 状态切换时机
- 位置：`AkSessionClose` 中两次 `session->Lock` 临界区
- 现状（快照）：先置 `AkStateClosing`；REMOVE_ALL 之后、sweep 之前置 `AkStateClosed`，同时把 `TransportReady/HeartbeatRunning` 置 FALSE。
- 句柄化后：建议改为“sweep 与 retire 完成后再置 Closed”，sweep 期间保持 Closing（决策 D8）。理由：当前语义下，`AkQuerySessionState` 可能看到 `Closed` 但 `DiskCount > 0`，宿主会误判“关闭已完成”。无论选哪种，都要在文档里写死。
- 风险：中。不是内存安全问题，但会让宿主在 close 未完成时释放资源。

### [L6] 停止心跳
- 位置：`session.c` 的 `AkSessionStopHeartbeat`
- 现状：`SetEvent(StopEvent)` → `CancelSynchronousIo(HeartbeatThread)` → `WaitForSingleObject(INFINITE)`；心跳线程可能在 `AkProtocolSendHeartbeat` 或 `AkSessionRecordCommandFailure` 里。
- 句柄化后：保持；要求 stop 必须在 `AkSessionDestroyLocked` 之前完成，且 `HeartbeatThread` 句柄在 join 后才 `CloseHandle`。debug 可以加预算/探针（决策 D11），release 保持“不返回”。
- 风险：高。心跳线程持有裸 session 指针；如果 destroy 先跑，就是 UAF。

### [L7] REMOVE_ALL 重试
- 位置：`session.c` 的 `AkSessionRemoveAllDisksWithRetry`、`AkSessionRemoveAllStatusIsRetryable`、`AkSessionTransportStillReady`
- 现状：`BUSY/DELETE_PENDING/TIMEOUT/CANCELLED/UNSUCCESSFUL` 且 transport 仍可用时每 10ms 重试；`SUCCESS`/`NOT_FOUND` 收口为成功；否则返回最后错误。
- 句柄化后：保持；明确它运行在独占 `LifecycleLock` 内（close 或 RemoveAll），因此重试期间所有 create/remove/notify/report 都被挡住。release 无界，需要诊断可见性（G4）。
- 风险：中。长重试会放大 close 的等待时间，但不破坏内存安全。

### [L8] 关闭期间唤醒消费者
- 位置：`AkSessionClose` 中两次 `SetEvent(ResponseQueue.WaitEvent)` / `SetEvent(SessionNoticeQueue.WaitEvent)`
- 现状（快照）：一次在置 Closed 后、sweep 前；一次在 retire 会话 entry 后、释放独占门之前。目的：让在 retire 之前 pin 到的等待者归还 pin。
- 句柄化后：保留两次唤醒；文档说明这是“pin 排空”的必要条件。任何新增的会话级等待（未来 API）都必须被 close 唤醒，否则 `AkSessionWaitForFinalRef` 会永久挂起。
- 风险：高。漏唤醒会直接让 `AkClose` 不返回。

### [L9] sweep 所有盘
- 位置：`session.c` 的 `AkSessionSweepDisksLocked`
- 现状（快照）：在独占门内遍历 entry，先保存 `SessionNext`，对每个 entry `AkDiskTeardownEntry(..., SessionSweep)` 后 `AkDiskRetireEntry`，最后把链表头置 NULL。
- 句柄化后：保留；必须保证 teardown 的“停 worker/关回调闸门/等宿主回调”完整执行，再 retire；sweep 期间不释放 session（close 的 pin 持有）。
- 风险：高。sweep 是 `disk_ctx` 生命周期的最后一道保证；跳过 join 或提前关 transport 都会 UAF。

### [L10] 会话 entry retire
- 位置：`session.c` 的 `AkSessionRetireEntry`
- 现状（快照）：bucket 独占锁内置 `Retired=1` 并摘链；随后归还句柄表那 1 份引用并唤醒 close 等待者。
- 句柄化后：保持。要求 retire 必须在 sweep 之后（否则新 lookup 失败但盘还在，语义混乱），且在释放独占门之前（否则新调用可能在 close 等 pin 期间又 pin 进来）。
- 风险：高。retire 是“新调用停止产生”的线性化点。

### [L11] 等待 pin 排空与最终销毁
- 位置：`session.c` 的 `AkSessionWaitForFinalRef`、`AkSessionDestroyLocked`、末尾 `AkFree`
- 现状（快照）：释放独占门后，在 `PinLock` 下等 `Refs <= 1`；然后销毁队列/StopEvent/ControlFile，打印日志，`AkFree(session)`、`AkFree(entry)`。
- 句柄化后：保持；要求顺序严格为“释放门 → 等 pin → destroy → free”。不能在持门时等 pin（D5 死锁）；不能先 free 再 destroy；`AkSessionDestroyLocked` 不能触碰 entry。
- 风险：高。这是整套模型的收口点。

### [L12] `AkSessionRemoveAllDisks` 的会话级清扫
- 位置：`session.c` 的 `AkSessionRemoveAllDisks` / `AkSessionRemoveAllDisksObject`
- 现状（快照）：独占门 → transport 检查 → REMOVE_ALL → sweep → 释放门；失败时保持链表；不释放 session、不等外部 pin。
- 句柄化后：保持；补一条：RemoveAll 返回后，被 retire 的盘句柄一律 `NOT_FOUND`，未参与的会话 pin 继续有效。它与 close 的区别只有“是否 retire 会话 entry、是否释放对象”。
- 风险：中。

### [L13] 注册盘 entry
- 位置：`session.c` 的 `AkSessionRegisterDiskEntry`
- 现状：在 `session->Lock` 独占下检查 Running、target 唯一、分配 runtime id、插入链表、写对象 State、`DiskCount++`。
- 句柄化后：保留；在头文件里写明“调用方必须持有 `LifecycleLock` 共享门”，否则 create 与 sweep 的线性化失效；target 唯一性检查在锁内完成。
- 风险：中。当前调用点正确，风险是未来新增建盘路径漏门。

### [L14] 注销盘 entry
- 位置：`session.c` 的 `AkSessionUnregisterDiskEntry`
- 现状：在 `session->Lock` 独占下按 entry 指针摘链、递减 `DiskCount`、清 `SessionNext`；不在链表里是空操作。
- 句柄化后：保留；要求只在 `AkDiskRetireEntry` 里调用（调用方已持有 `LifecycleLock` 共享或独占），并且对“从未注册”的 entry 幂等。
- 风险：中。

### [L15] transport 快照与 tx id
- 位置：`session.c` 的 `AkSessionAcquireTransport`、`AkSessionIsTransportAvailable`、`AkSessionAllocateTxId`、`AkSessionSnapshotTransport`
- 现状：都在 `session->Lock` 下读/写字段；`AcquireTransport` 返回裸 `ControlFile` 和 session id；`AllocateTxId` 递增 `NextTxId`。
- 句柄化后：保留；调用者必须持有会话引用（见 S8）。`ControlFile` 的 `CloseHandle` 只允许发生在所有盘 worker 已 join、所有 pin 已归还之后。
- 风险：高。返回裸 HANDLE 是当前设计里最容易被误用的内部接口。

### [L16] 打开失败时的 REMOVE_ALL 兜底
- 位置：`AkSessionOpen` 中 StopEvent/首次 heartbeat/心跳线程创建失败的分支
- 现状：在销毁前用 `ControlFile` 发 `RemoveAllDisks(..., YUMEDISK_SESSION_CLOSE_FLAG)`，忽略返回值。
- 句柄化后：保留；确保这个调用发生在 transport 仍可用时，且失败不阻止本地资源回收。
- 风险：低。

### [L17] 会话统计写入
- 位置：`session.c` 的 `AkSessionRecordCommandFailure/ProtocolFailure/SetBroken`、`AkDiskRecordCommandFailure/ProtocolFailure`（`disk/state/state.c`）
- 现状：都在 `session->Lock` 独占下写 `Stats`/`State`；`SetBroken` 还置 Lifecycle Broken、TransportReady FALSE 并推 Broken notice。
- 句柄化后：保持；注意 `AkSessionSetBroken` 在 close 期间可能把 `Closing` 覆盖成 `Broken`，close 之后会再置 `Closed`，这不是内存问题但会让状态快照出现 Broken。建议在 close 的 Critical 区里拒绝 Broken 覆盖（决策 D8 的附带项）。
- 风险：中。

### 1.4 response / notice 队列

### [Q1] response 队列归属
- 位置：`struct AK_RESPONSE_QUEUE`、`src/event/event.c`
- 现状：队列内嵌在 session 对象里；push 由盘 worker/event/track 通过裸 `disk->Session` 调用；pop 由宿主通过 `AkWaitResponse/AkPollResponse`（先 lookup+pin）调用。`Lock` 保护所有字段。
- 句柄化后：队列生命周期跟随 session；destroy 只能在 pin 排空后；push 路径必须持有会话引用（盘 entry 已持有）。不得把队列单独 refcount。
- 风险：中。push 路径的来源都是盘 worker，盘 entry 的会话引用提供了保证；未来新增异步源要显式持引用。

### [Q2] notice 队列归属
- 位置：`struct AK_SESSION_NOTICE_QUEUE`、`event.c` 的 `AkSessionNoticeQueuePush*`
- 现状：与 Q1 同构；`BrokenQueued` 防重；push 失败会置会话 Broken。
- 句柄化后：同 Q1。
- 风险：中。

### [Q3] 队列扩容失败
- 位置：`event.c` 的 `AkResponseQueueGrowLocked` / `AkSessionNoticeQueueGrowLocked` 及其调用方
- 现状：扩容失败时累计 Dropped/ProtocolFailures，置 Lifecycle Broken、TransportReady FALSE，释放锁后推 Broken notice（response 队列）或直接返回（notice 队列）。
- 句柄化后：保持；注意这段代码在 `session->Lock` 内改 Lifecycle，close 也改 Lifecycle，二者由同一把锁串行，安全。
- 风险：低。

### [Q4] `WaitEvent` 生命周期
- 位置：`event.c` 的 Wait/Poll 实现；`session.c` 的 `AkSessionDestroyLocked`
- 现状（快照）：Wait 在 pin 期间复制 `WaitEvent` 句柄并等待；close 先 SetEvent 两次，等 pin 排空后才 `CloseHandle`。
- 句柄化后：保留；禁止在 `AkSessionDestroyLocked` 之外关闭 WaitEvent；禁止在 pin 未排空前 destroy 队列。
- 风险：高。这是基线最直接的 UAF 之一。

### [Q5] 消费者退出语义
- 位置：`event.c` 的 Wait/Poll 返回码；`BackendRust/src/runtime/dispatch.rs` 的 `run_signal_loop`
- 现状：失效句柄返回 `NOT_FOUND`；BackendRust 信令线程把除 `TIMEOUT/NO_MORE_ENTRIES/DEVICE_NOT_READY` 之外的返回都当成致命错误并停止。
- 句柄化后：定义 `NOT_FOUND` 为“会话已关闭”，消费线程应干净退出，而不是 `signal_stop` 记故障。需要改 BackendRust（B7）。
- 风险：中。

### [Q6] Broken 通知的去重与时机
- 位置：`AkSessionNoticeQueuePushBroken`、`AkSessionSetBroken`、心跳失败路径
- 现状：`BrokenQueued` 只允许入队一次；close 不会清除该标记。
- 句柄化后：保持；文档说明 Broken 可能在 close 期间产生，但 close 之后句柄失效，宿主不应再依赖 notice。
- 风险：低。

### 1.5 盘路径对会话的使用

### [D1] 建盘入口
- 位置：`disk/lifecycle/lifecycle.c` 的 `AkDiskCreate`
- 现状（快照）：见 A8。关键点：会话 pin 覆盖整个 create；共享门覆盖从“取 transport”到“写 `*out_disk`”；失败路径 `AkDiskAbortCreate` 在释放门前 retire entry 或 free 对象。
- 句柄化后：保留；把“pin → 共享门 → transport → entry → 注册 → worker → 协议 → out”写成不可重排的顺序；任何一步失败都不能让 entry 留在表里或链表里。
- 风险：高。create 是唯一同时触碰会话句柄表、盘句柄表、会话链表的路径。

### [D2] 建盘失败收口
- 位置：`lifecycle.c` 的 `AkDiskAbortCreate`
- 现状（快照）：`AkDiskSetLastError` → `AkDiskReleaseResources`（停 worker/清事件/关 StopEvent/清探针）→ 有 entry 则 `AkDiskRetireEntry`，否则 `AkFree(disk)` → 释放共享门 → 归还会话 pin。
- 句柄化后：保留；要求 `AkDiskReleaseResources` 对“worker 只启动了一半”的盘也安全（`AkDiskStopWorkers` 已按实际线程句柄计数），并要求顺序“先 teardown 再 retire 再放门”。
- 风险：高。失败路径最容易留下“entry 已发布、对象已释放”或相反的状态。

### [D3] 单盘 remove
- 位置：`lifecycle.c` 的 `AkDiskRemove`
- 现状（快照）：`AkDiskLookupPin` 盘句柄 → 取 `entry->Session` → 共享 `LifecycleLock` → 复查 entry retired → 在 `disk->Lock` 内 CAS Removing（否则 BUSY）→ 发停止信号 → 取 transport → REMOVE_DISK 重试 → 发 Removed 事件 → `AkDiskTeardownEntry` → `AkDiskRetireEntry` → 释放共享门 → `AkDiskUnpin`。
- 句柄化后：保留；强调“先 lookup+pin，再取共享门”的顺序不能反（否则死锁）；“先放门再 unpin”也不能反（避免 close 持门等 pin）。`entry->Session` 的存活由盘 entry 的会话引用保证。
- 风险：高。remove 是会话 pin/门顺序的核心样例。

### [D4] notify / report 的会话取用
- 位置：`lifecycle.c` 的 `AkDiskNotifyDataChanged` / `AkDiskReportStagingAdopted`；`disk/state/state.c` 的 `AkDiskPrepareNotifyDataChanged`
- 现状（快照）：盘句柄 lookup+pin → 共享门 → 复查 retired → `AkDiskPrepareNotifyDataChanged` 在 `disk->Lock` 下检查 Running 并返回 `disk->Session` 裸指针 → `AkSessionAcquireTransport` → 发控制命令 → 放门、unpin。
- 句柄化后：保留；`AkDiskPrepareNotifyDataChanged` 返回裸 session 的做法可以保留（调用方持有盘 pin + 共享门），但要在注释里写清楚“返回值只在当前盘 pin + 共享门期间有效”。也可以改成直接在该函数内部取 transport 快照，减少裸指针外泄（推荐，改动小）。
- 风险：高。当前正确性依赖“盘 pin + 共享门”两个条件同时成立，文档没有写。

### [D5] 盘查询
- 位置：`lifecycle.c` 的 `AkDiskQueryState/Stats/WaitState`
- 现状（快照）：`AkDiskLookupPin` → 在 `disk->Lock` 下拷贝（WaitState 用 try-lock）→ unpin。查询不取会话 `LifecycleLock`；会话对象由盘 entry 的会话引用保活。
- 句柄化后：保留。文档明确：查询可以在 close 期间安全执行；entry retire 后返回 `NOT_FOUND`；对象内存由 pin 保活，但 `disk_ctx` 契约不由查询延长。
- 风险：中。

### [D6] 事件 worker
- 位置：`src/disk/event/event.c` 的 `AkDiskEventWorkerThreadProc`
- 现状：线程上下文持 `AK_DISK*`；用 `disk->Session` 调 `AkSessionAcquireTransport`、`AkSessionAllocateTxId`、`AkResponseQueuePush`；停机时取消在飞 event slot 并退出。
- 句柄化后：保持；会话对象必须活到 worker join（由盘 entry 的会话引用 + teardown join 保证）。不得在 worker 里直接使用宿主句柄或 lookup。
- 风险：高。任何“先释放会话再 join worker”的顺序都会 UAF。

### [D7] 读/写 worker
- 位置：`src/disk/read/worker/worker.c`、`src/disk/write/worker/worker.c`
- 现状：线程上下文持 `AK_DISK*`；通过 `disk->Session` 取 transport、tx id，投批/ACK；停机由 `AkDiskStopWorkers` join。
- 句柄化后：同 D6。
- 风险：高。

### [D8] 读写批的 tx id
- 位置：`src/disk/read/batch/batch.c`、`src/disk/write/slot/batch.c`
- 现状：`AkSessionAllocateTxId(disk->Session)` 生成 batch id；在 worker 线程内调用。
- 句柄化后：同 D6；`NextTxId` 由 `session->Lock` 保护，不需额外 pin。
- 风险：中。

### [D9] 写最终事件的投递
- 位置：`src/disk/write/track/track.c` 的 `AkDiskEmitWriteFinalEvent`
- 现状：用 `disk->State/Params/Session` 组 response 并 `AkResponseQueuePush(disk->Session, ...)`；在 worker 线程内调用。
- 句柄化后：同 D6；队列在会话 pin 排空前不能销毁。
- 风险：中。

### [D10] 盘级错误统计写入会话
- 位置：`disk/state/state.c` 的 `AkDiskRecordCommandFailure` / `AkDiskRecordProtocolFailure`
- 现状：先取 `disk->Session->Lock` 写会话 Stats/State，再取 `disk->Lock` 写盘 State；锁序 `Session.Lock -> Disk.Lock`。
- 句柄化后：保持；会话对象由盘 entry 引用保活。不得改成先取 `disk->Lock` 再取 `session->Lock`（会与 `AkDiskPrepareNotifyDataChanged` 一类路径形成反向）。
- 风险：中。锁序反转会导致死锁。

### [D11] “会话活得比盘久”的隐含假设
- 位置：全仓（`disk->Session` 的所有解引用点）
- 现状：基线没有引用计数，只靠“先 remove 所有盘、再 close”的宿主顺序；AppKernel 内部 sweep 试图兜底，但 create/sweep 竞态会破坏它。
- 句柄化后：把假设改成可证明的引用计数：盘 entry 持会话引用，盘对象在 entry 存活期间不会失去 session；sweep 在独占门内 retire 全部盘；close 等引用归零。任何新代码都不能再依赖“宿主会先删盘”。
- 风险：高。这是基线最根本的寿命假设，也是句柄化要替换的核心。

### [D12] teardown 顺序与 worker join
- 位置：`lifecycle.c` 的 `AkDiskTeardownEntry` / `AkDiskReleaseResources`、`disk/worker/worker.c` 的 `AkDiskStopWorkers`
- 现状：置 Closed → `AkDiskStopWorkers`（发停止信号、join、超预算关回调闸门并等待、再 join）→ 清事件链表 → `CloseHandle(StopEvent)` → 清等待探针。teardown 不返回失败；停不下来就不返回。
- 句柄化后：保持；顺序必须是“先停 worker/回调，后关会话 transport，后释放会话”。sweep 和单盘 remove 共用这条路径。
- 风险：高。`disk_ctx` 与 `ControlFile` 的最终安全都靠这条顺序。

### [D13] 盘 entry 释放时归还会话引用
- 位置：`disk/handle/handle.c` 的 `AkDiskFreeEntry`
- 现状（快照）：先 `AkFree(object)`、`AkFree(entry)`，再 `AkSessionReleaseEntry(session_entry)`；之后不再访问 session。
- 句柄化后：保留；保证“释放 entry 后不再读 entry”，并保证 `AkSessionReleaseEntry` 是最后一步。若未来对象析构需要日志/统计，必须在 free 之前、仍持有会话引用时做。
- 风险：高。顺序反了就是 use-after-free。

### 1.6 心跳线程

### [W1] 心跳线程持有裸会话
- 位置：`session.c` 的 `AkSessionHeartbeatThreadProc`
- 现状：`CreateThread` 时把 `session` 直接作为 context；线程循环读 `StopEvent`、`OpenParams.HeartbeatIntervalMs`、`ControlFile`、`SessionId`，并写 Stats/State。
- 句柄化后：保持裸指针，但把它定义为“close 自己持有的引用”：close 在销毁前必须 `SetEvent + CancelSynchronousIo + Wait`。不允许其他路径释放会话。
- 风险：高。

### [W2] 心跳 transport 快照
- 位置：`AkSessionHeartbeatThreadProc` 中的 `AkSessionSnapshotTransport`
- 现状：在 `session->Lock` 共享下取 ControlFile/SessionId/TransportReady，然后在锁外发 heartbeat。
- 句柄化后：保持；`ControlFile` 的关闭必须晚于线程 join。锁外使用 HANDLE 是安全的，因为 close 不会在 join 前关它。
- 风险：中。

### [W3] 心跳失败与 Broken
- 位置：心跳线程的失败分支、`AkSessionSetBroken`
- 现状：wait 失败/协议失败时记录统计、置 Broken、推 notice、`SetEvent(StopEvent)` 退出。
- 句柄化后：保持；Broken 状态不影响句柄失效规则；close 仍然可以正常 retire。
- 风险：中。

### [W4] 心跳统计
- 位置：心跳线程末尾的 `Stats.HeartbeatSent` / `State.HeartbeatRunning`
- 现状：在 `session->Lock` 独占下写。
- 句柄化后：保持。
- 风险：低。

### [W5] 心跳 join 与销毁顺序
- 位置：`AkSessionStopHeartbeat`、`AkSessionDestroyLocked`
- 现状：close/open 失败路径都会先 stop 再 destroy；`DestroyLocked` 再 `CloseHandle(HeartbeatThread)`。
- 句柄化后：保留；禁止在 stop 之前关 `StopEvent` 或 `HeartbeatThread`。
- 风险：高。

### [W6] worker 与 close 的并发
- 位置：sweep 的 `AkDiskTeardownEntry`、close 的 `AkSessionDestroyLocked`
- 现状：sweep 在独占门内逐个 teardown，join 完所有 worker 后才 destroy 队列/transport；close 的 pin 持有会话对象。
- 句柄化后：保留；这是“close 期间盘还在跑 I/O”的唯一收口路径。close 必须先等共享门持有者（create/remove/notify/report）退出，再 sweep；sweep 的 join 不设超时。
- 风险：高。任何“先关 transport 再停 worker”的优化都会让在飞 I/O 使用已关闭的 HANDLE。

### 1.7 BackendRust 侧

### [B1] FFI 声明
- 位置：`windows/BackendRust/src/appkernel.rs` 的 `struct AkSession` 与 `unsafe extern "C"` 块
- 现状：`AkSession` 是 `[u8; 0]` 的 opaque 类型；声明了 `AkOpen/AkClose/AkQuerySessionState/AkQuerySessionStats/AkWaitResponse/AkPollResponse/AkWaitSessionNotice/AkPollSessionNotice/AkCreateDisk` 等。没有声明 `AkRemoveAllDisks`（当前未使用）。
- 句柄化后：签名不变；注释明确“handle 是 opaque id，不是指针，不可解引用”。如未来要用 `AkRemoveAllDisks` 再补声明。Rust 侧类型不需要改。
- 风险：低。

### [B2] `Inner.session: Mutex<usize>`
- 位置：`windows/BackendRust/src/runtime/model.rs` 的 `struct Inner`
- 现状：存储 `AkOpen` 返回的句柄数值；`0` 表示未打开。`open` 在持有该 Mutex 期间完成 `AkOpen`、查询、启动线程；`close_inner` 在 join 线程后取同一 Mutex、调用 `AkClose`、清 0。
- 句柄化后：保留 `usize`（值语义从指针变 id，不影响存储）；把它文档化为“已发布的会话句柄，只能传给 AppKernel，不能解引用”。`open` 的“持锁跨 FFI/建线程”行为保持不变，避免 open/close 交错。
- 风险：中。当前所有 FFI 使用点都通过这个字段，任何绕过 Mutex 的读取都会拿到过期句柄（虽然现在会得到 NOT_FOUND 而不是 UAF）。

### [B3] `BackendContext::open`
- 位置：`runtime/lifecycle.rs` 的 `open`
- 现状：检查已打开/关闭中 → 建 stop event → `AkOpen` → 存 `session` → `AkQuerySessionState` 打日志 → 建提交/信令线程。
- 句柄化后：保持；`AkOpen` 成功即得到非零句柄；如果后续 `AkQuerySessionState` 返回 `NOT_FOUND`（理论不应发生），应视为打开失败并清理，而不是继续安装会话。
- 风险：中。

### [B4] `close_inner` 的关闭顺序
- 位置：`runtime/lifecycle.rs` 的 `close_inner`
- 现状：置 closing → 取 `create_gate` → SetEvent 停信号 → join 信号线程 → 关提交通道并 join → `remove_all_managed_disks_internal` → 取 session 锁调 `AkClose` → 清 `session=0` → `discard_all_disk_runtime_state` → 关 stop event。
- 句柄化后：保持；要求“先 join 所有可能调用会话 API 的线程，再 `AkClose`”；`AkClose` 返回后所有盘句柄失效，`discard_all_disk_runtime_state` 只是防御性清理。并发 `remove_managed_disk_*` 与 close 的 `remove_all` 靠 runtime 的 `removing/removed` 闸门串行；必须验证 `AkClose` 之前 `release_disk_media` 一定完成（决策 D13）。
- 风险：高。close 与另一个线程的 remove 交错，是 BackendRust 侧最容易复现 UAF/媒体所有权错乱的路径。

### [B5] 诊断快照
- 位置：`runtime/diagnostics.rs` 的 `fill_*` 中 `inner.session.try_lock()`
- 现状：持有 session Mutex 的 `try_lock` 结果期间调用 `AkQuerySessionState/Stats`；Mutex 阻止 close 同时 `AkClose`。
- 句柄化后：保持；即使拿到的是已 retire 的句柄，查询也只会返回 `NOT_FOUND`，不会崩溃。建议把 `NOT_FOUND` 映射为“closed”而不是 `session_last_error`。
- 风险：中。

### [B6] `query_open_session_state`
- 位置：`runtime/lifecycle.rs`
- 现状：加锁读取 session 数值后立即放锁，然后在锁外调用 `AkQuerySessionState`；理论上 close 可以在这两步之间完成并释放旧会话（基线 UAF）。
- 句柄化后：句柄失效会得到 `NOT_FOUND`；建议把 `NOT_FOUND` 映射为 “closed”，把 `DEVICE_NOT_READY` 保留为状态文本。若要求更强的快照一致性，可以重新加锁跨 FFI，但会增加 close 等待。
- 风险：中。功能级问题，不再是内存安全问题。

### [B7] 信令循环
- 位置：`runtime/dispatch.rs` 的 `run_signal_loop`
- 现状：每轮从 `Inner.session` 读一次句柄，然后多次调用 `AkPollResponse/AkPollSessionNotice/AkWaitResponse`；close 会先 join 该线程再 `AkClose`，所以正常运行期间句柄有效。
- 句柄化后：保持；把 `NOT_FOUND` 视为“会话已关闭”并干净退出，不要调用 `signal_stop` 记故障（决策 D10）。
- 风险：中。

### [B8] `remove_disk_runtime` 的状态处理
- 位置：`runtime/disks.rs` 的 `remove_disk_runtime`
- 现状：runtime 写锁内检查 `removing/removed/creating/handle/session`，置 `removing`，调 `AkRemoveDisk`；任何非 `SUCCESS` 都复位 `removing` 并返回 `RemoveFailed(status)`。
- 句柄化后：`NOT_FOUND` 必须按“已经删除”成功处理，继续执行 `release_disk_media`、清 handle、`erase_disk_runtime_if_same`；`DEVICE_BUSY` 才保留重试语义（`is_retryable_remove`）。否则 close 会留下一个已在 AppKernel 侧释放、但本地 media 未释放的 runtime（泄漏/数据丢失）。
- 风险：高。这是 BackendRust 侧最重要的语义修正。

### [B9] `remove_all_managed_disks_internal`
- 位置：`runtime/disks.rs`
- 现状：快照 runtime 列表，逐个 `remove_disk_runtime(..., Discard)`；`Err` 分支只记日志并把 handle 清 0，不释放 media。
- 句柄化后：`NOT_FOUND` 不应进入 `Err`；若仍失败，必须保证不会在 close 后留下非零 handle 或未释放 media。`Ok(None)`/`removed` 的提前返回必须与 `removing` 闸门配合，确保 `release_disk_media` 已经完成。
- 风险：高。

### [B10] 建盘门与会话读取
- 位置：`runtime/disks.rs` 的 `try_create_managed_disk`
- 现状（工作区已改）：先取 `create_gate`，再在门内读 `Inner.session` 和 `closing`；`AkCreateDisk` 使用门内读到的句柄。
- 句柄化后：保留。会话句柄化后，即便读到旧句柄也只会得到 `NOT_FOUND`/`DEVICE_NOT_READY`，但门内读取仍然是必要的，用于避免“close 完成、open 安装新会话”之间的错配。
- 风险：中。当前回归测试 `create_acquires_create_gate_before_reading_session` 必须保留。

### [B11] `build.rs` 源文件清单
- 位置：`windows/BackendRust/build.rs`
- 现状（快照）：列出 AppKernel 的 C 源文件，但**没有** `src/disk/handle/handle.c` 和 `src/session/session_handle.c`；`rerun-if-changed` 也没有它们。
- 句柄化后：必须补上两个文件与头文件；否则 BackendRust 的 C 编译会缺 `AkDiskLookupPin`/`AkSessionLookupPin` 等符号，链接失败。CMakeLists 已包含这两个文件（快照时已补），两处必须一致。
- 风险：高（构建阻断，非运行期）。

### [B12] `BackendRust-SDK文档.md`
- 位置：`windows/BackendRust/BackendRust-SDK文档.md`
- 现状：描述 handle/creating/RemoveError/notify 前置条件；仍把 `RemoveFailed` 当作统一失败。
- 句柄化后：更新为“handle 是 opaque id”；删除“只有在 runtime 表内 handle 才有效”的隐含指针语义；写明 `NOT_FOUND = 已删除/已关闭`、`DEVICE_BUSY = 进行中`、close 等待 pin 与 `release_disk_media`。
- 风险：低。

### [B13] 现有测试
- 位置：`windows/BackendRust/src/runtime/tests.rs`
- 现状：`create_disk_requires_open_session`、`create_acquires_create_gate_before_reading_session`、`remove_without_open_session_returns_error`、`remove_all_clears_handle_when_removal_fails`、`notify_data_changed_requires_open_session` 等。测试使用假会话数值，不进入真实 AppKernel。
- 句柄化后：保留这些测试；新增 `AkRemoveDisk` 返回 `NOT_FOUND` 的用例（必须走成功清理），以及 `DEVICE_BUSY` 重试用例；`remove_all_clears_handle_when_removal_fails` 仍可用 `SessionNotOpen` 覆盖本地失败路径。
- 风险：中。现有测试不覆盖真实句柄生命周期，需要 C/集成侧补充。

### 1.8 调用方（rust-cli / tauri / Layer3）

### [C1] rust-cli host 层
- 位置：`windows/rust-cli/src/cli/host/mod.rs` 的 `query_session_state_text`
- 现状：只通过 `BackendContext` 拿会话状态文本，不直接持有 `AK_SESSION*`。
- 句柄化后：无需改；跟随 BackendRust 的 `NOT_FOUND -> closed` 文本。
- 风险：低。

### [C2] rust-cli `test` 子命令
- 位置：`windows/rust-cli/src/cli/test/mod.rs`（`session-close-200`、`is_retryable_remove`、close/remove race 用例）
- 现状：通过 BackendRust 反复 open/close；`is_retryable_remove` 只把 `RemoveFailed(DEVICE_BUSY)` 视为可重试；`session-close left N managed disk(s)` 断言 close 后盘表为空。
- 句柄化后：`NOT_FOUND` 必须归入“已删除/已关闭”，不能当失败；`session-close-200` 依赖 close 返回后盘表确实清空（BackendRust 的 close gate + AppKernel 的 sweep 都要成立）。如果非 owner `AkClose` 提前返回（D3），测试不要从并发 close 角度依赖它。
- 风险：中。

### [C3] tauri 会话服务
- 位置：`windows/tauri-client/src-tauri/src/backend/app_session_service.rs`
- 现状：`state.backend.close()` / `state.backend.open()` / `query_session_state_text()`，不直接持有 AppKernel 句柄。
- 句柄化后：无需改；跟随 BackendRust 的 open/close 语义。
- 风险：低。

### [C4] tauri 退出路径
- 位置：`windows/tauri-client/src-tauri/src/workflow/backend_runtime/mod.rs`、`state/client_state.rs`
- 现状：退出时 `backend.close()`；诊断注册 `register_appkernel_budget_probe`。
- 句柄化后：无需改；预算探针若要覆盖会话 close，需要 BackendRust 增加会话等待状态（G2）。
- 风险：低。

### [C5] Layer3AppKernelProbe
- 位置：`windows/Layer3AppKernelProbe/Layer3AppKernelProbe.cpp`
- 现状：通过 `GetProcAddress` 取 `AkOpen/AkClose/AkCreateDisk` 等；保存 `AK_SESSION*`、`AK_DISK*`，打印 `%p`，只原样回传，不解引用；单线程控制面，remove 后不再使用。
- 句柄化后：无需改；打印出来会是小整数而不是堆地址，这符合 opaque 语义。可以把它扩展成并发回归宿主（两个 remove、create/close 并发）。
- 风险：低。

### 1.9 测试与文档

### [T1] AppKernel 侧测试
- 位置：`windows/AppKernel` 无单元测试；实际编译覆盖来自 `windows/BackendRust/build.rs`，运行覆盖来自 `Layer3AppKernelProbe` 和 rust-cli/tauri。
- 现状：没有 C 侧并发测试；会话句柄化的大量竞态只能靠代码审查和集成测试。
- 句柄化后：至少新增一个 C/C++ 并发用例集（可扩展 Layer3 probe）覆盖：并发 close/close、close/create、close/remove、close/query、remove 期间 QueryDiskWaitState、response 消费者在 close 期间归还 pin。
- 风险：高。没有验收用例，回归无法证明。

### [T2] `AppKernel-SDK文档.md`
- 位置：`windows/AppKernel/AppKernel-SDK文档.md`
- 现状（快照）：§2 已写“两个句柄都是 64 位 id 编码”；§6.1/6.3/6.4 已按句柄语义改写；但 §6.2 仍写“`AkClose` 不得与 `AkCreateDisk` 并发、`AK_SESSION*` 没有句柄化”，§6.6/6.7 未写 lookup/`NOT_FOUND`，§3 写“行为变化应当 bump 版本”。
- 句柄化后：按下表改写。**以 `include/appkernel.h` 为最终事实来源**。
- 风险：中。文档矛盾会直接误导宿主。

### [T3] `AppKernel设计文档.md`
- 位置：`windows/AppKernel/AppKernel设计文档.md`
- 现状（快照）：§4.1 写盘句柄化但明确“`AK_SESSION*` 仍是裸指针，本轮没有句柄化”；§9 写“`AkClose` 仍不得与 `AkCreateDisk` 并发”、锁序只提到 `Session.PinLock` 是叶子锁。
- 句柄化后：§4.1 改为“两种句柄都是 id + 表 + pin/retire”；§5.2 补会话 close 的 sweep/pin 排空；§9 重写锁序、close 与 create 的并发语义、`PinLock/CV` 层级、`AkClose` 等待点。
- 风险：中。

### [T4] `docs/protocols/driver-app/close-invariants.md`
- 位置：`docs/protocols/driver-app/close-invariants.md`
- 现状：App 侧约定“单盘删除、RemoveAll、会话销毁共用一把拆卸锁；调用方不得并发 `AkClose` 与 `AkRemoveDisk`”；`I5` 只描述内核层实例快照。
- 句柄化后：补用户态句柄表 + 会话 retire 的描述；把“调用方不得并发”降级为历史约定（当前实现已能安全处理盘侧并发；会话 close 的并发语义按 D3 定稿）。
- 风险：低。

### [T5] yddr / 诊断文档
- 位置：`docs/projects/driver/testing.md`、`windows/yddr/product/src/budget.rs`
- 现状：预算探针只覆盖 `appkernel-disk-wait`（逐盘 WaitStage）。
- 句柄化后：如果新增会话等待探针，同步文档；否则明确记录“会话 close 的等待不可观测”。
- 风险：低。

### [T6] `include/appkernel.h` 注释
- 位置：`include/appkernel.h`
- 现状（快照）：session/disk 句柄注释已更新；`AkClose` 注释写“第一个进入者是 close owner……并发 close 的其他调用者可能在实际销毁完成前返回”。
- 句柄化后：保留并补齐 §6.1 的错误码矩阵；`AkClose` 注释与 D3 的最终选择必须一致。
- 风险：低。

### [T7] 代码内注释与命名
- 位置：`session_handle.h/.c`、`disk/handle/handle.h/.c`、`session.h`、`internal.h`
- 现状：注释已经大量描述 pin/retire/锁序；但仍把一些函数叫 `AkSessionDestroy`/`AkSessionAcquireTransport`，容易被误认为公开入口。
- 句柄化后：内部函数统一加 `Object`/`Entry` 后缀或注释“非宿主入口”；`AkSessionDestroy` 改名为 `AkSessionDestroyUnpublished` 之类，明确只用于 open 失败路径。
- 风险：低。

### 1.10 诊断与无界等待

### [G1] `AkQueryDiskWaitState` 的覆盖面
- 位置：`include/appkernel.h`、`lifecycle.c`
- 现状：逐盘探针覆盖 RemoveRetry / StopWorkersJoin / HostCallbackDrain / Rejoin / SessionSweep / Teardown；查询本身 lookup+pin，retire 后 `NOT_FOUND`。
- 句柄化后：保留；会话 sweep 时每个盘的 Stage 是 `SessionSweep`，可以间接观察 close 的 sweep 阶段。
- 风险：低。

### [G2] 会话 close 没有对应探针
- 位置：`session.c` 的 `AkSessionClose`
- 现状：close 的四个主要等待（heartbeat join、REMOVE_ALL 重试、pin 排空、sweep 内的逐盘 join）中，只有 sweep 内的逐盘阶段能通过盘的 WaitStage 看到；heartbeat join 与 pin 排空完全不可观测。
- 句柄化后：决策 D11。可选方案：① 新增 `AK_SESSION_WAIT_STAGE` + `AkQuerySessionWaitState`（ABI 扩大，但诊断价值高）；② 复用 `AK_DISK_WAIT_STAGE` 增加会话阶段（枚举已公开，追加值需要文档说明）；③ 只在日志里记录阶段时间戳。推荐 ① 或 ③，取决于是否愿意扩 ABI。
- 风险：中。release 下 close 卡住时无法定位。

### [G3] YDDR 预算探针
- 位置：`windows/yddr/product/src/budget.rs` 的 `register_appkernel_budget_probe`
- 现状：只调用 `BackendDiagnosticHandle::try_worst_disk_wait_state()`，即逐盘探针；没有会话维度。
- 句柄化后：如果采用 G2 的方案 ①，把会话等待纳入同一个 budget probe；否则保持现状并在文档中声明盲区。
- 风险：中。

### [G4] release 构建的无界等待清单（AK_SESSION 相关）
- 位置：`session.c`、`lifecycle.c`、`disk/worker/worker.c`
- 现状：
  1. `AkSessionStopHeartbeat` 的 `WaitForSingleObject(HeartbeatThread, INFINITE)`；
  2. `AkSessionRemoveAllDisksWithRetry` 的无限重试（transport 可用时）；
  3. `AkSessionWaitForFinalRef` 的无限条件变量等待；
  4. sweep 内 `AkDiskStopWorkers` 的 join（release 无预算）。
- 句柄化后：这些等待保持“不返回”语义（数据面不做超时），但必须保证：① 都能被 close 的 SetEvent/retire 唤醒；② debug 构建有预算/断点；③ 诊断至少能通过日志或探针看到阶段。
- 风险：高。任何漏唤醒都会让 close 永久挂起，而宿主会误以为进程卡死。

### [G5] 日志
- 位置：`session.c` 的 close/open/heartbeat 日志
- 现状：记录 begin/transport/REMOVE_ALL 成功/失败/finish；没有时间戳和阶段耗时。
- 句柄化后：建议在 close 的关键阶段打点（lookup、gate acquired、heartbeat stopped、REMOVE_ALL done、sweep done、retire、pin drained），便于与 YDDR 对齐。
- 风险：低。

### [G6] YDDR_HOLD_POINT 覆盖
- 位置：`windows/yddr/src/hold.rs`（网络/数据面阻塞点）；AppKernel 没有 hold point。
- 现状：无法在 AppKernel 的 close/remove 阶段人为制造积压。
- 句柄化后：如需复现 close 卡住，可在 debug 构建的 `AkSessionWaitForFinalRef` / `AkSessionStopHeartbeat` / sweep 循环里加 hold hook；release 不启用。
- 风险：低。

---

## 2. 基线阻断项的精确竞态

以下描述“句柄化之前”的失败模式，用于说明为什么必须重构；工作区雏形已经修掉其中一部分，但接手时要确认每条都有对应实现与测试。

### 2.1 B-S1：close 释放会话后，新到达的调用踩裸指针
线程 A：`AkSessionClose(S)` 取 `TeardownLock` 独占，sweep 所有盘，`AkFree(S)`，释放锁。
线程 B：在 A 释放锁之后调用 `AkCreateDisk(S, ...)` / `AkQuerySessionState(S, ...)` / `AkRemoveAllDisks(S)`。基线实现直接解引用 `S`，UAF。
即使 B 在 A 释放锁之前到达，它也可能阻塞在 `TeardownLock` 上；A 释放对象后，B 从 `AcquireSRWLockExclusive` 返回到一把已释放的锁上，同样 UAF。
句柄化后的正确行为：B 的 `S` 在 A retire 之后 lookup 失败，返回 `NOT_FOUND`；A 在释放对象前等所有 pin 归零，B 不可能在 A 的 destroy 之后仍持有有效引用。

### 2.2 B-S2：close 销毁队列时，response/notice 消费者仍在等待
基线 close 在 sweep 后直接 destroy 队列并关 `WaitEvent`；一个已经进入 `AkWaitResponse` 的线程可能仍阻塞在该 HANDLE 上，或在唤醒后出队。`CloseHandle` 与等待并发，行为未定义。
句柄化后的正确行为：消费者 lookup+pin 后才取 `WaitEvent`；close 先 SetEvent 唤醒，再 retire，再等 pin 归零，最后 destroy 队列。消费者在 pin 期间看到的队列与事件句柄始终有效。

### 2.3 B-S3：create 与 close/sweep 交叉
基线 `AkDiskCreate` 在注册盘之后、启动 worker/协议/`*out_disk` 之前，盘已经对会话 sweep 可见；`AkSessionDestroyLocked` / `AkSessionRemoveAllDisks` 不与该 create 串行。sweep 可以释放一个仍在 create 中使用的盘对象。
BackendRust 侧还有“门外读 session 再取 create_gate”的变体：close 完成并 `AkClose` 旧 session、open 安装新 session 后，create 仍用旧指针进 `AkCreateDisk`。
句柄化后的正确行为：create 先 pin 会话，再在共享 `LifecycleLock` 内完成“发布 entry → 注册 → worker → 协议 → out_disk”；sweep 必须拿独占门，只能看到完整对象。BackendRust 侧保留“门内读 session”的修复。

### 2.4 B-S4：`disk->Session` 在会话释放后仍被 worker 使用
基线 close 的 sweep 与单盘 remove 共用 teardown，但 create/sweep 竞态可以让盘 entry 在 worker 启动前被释放；或者宿主在 close 返回后仍让某个回调/查询访问 `disk->Session`。worker 线程、event worker、track 最终事件都会解引用它。
句柄化后的正确行为：盘 entry 持会话引用；sweep 在独占门内逐个 teardown 并 join worker；close 等盘 entry 的会话引用归还后才 destroy transport/队列。`disk_ctx` 契约仍由 worker join + 回调闸门保证，不由会话 pin 延长。

### 2.5 B-S5：重复 close / 并发 close 的锁语义误导
基线 `TeardownLock` 让第二个 close 阻塞，但第一个 close 在释放锁之前已经 `AkFree(session)`；第二个 close 拿到的是已释放的锁。文档用“调用方不得并发 close”规避，但锁的存在暗示了串行化。
句柄化后的正确行为：第二个 close 的 lookup 要么在 retire 前成功（pin 住会话、在独占门内看到 Closing/Closed 后归还 pin），要么在 retire 后返回 `NOT_FOUND`；两种都不会碰已释放内存。是否让它等到销毁完成见 D3。

---

## 3. 推荐对象模型

### 3.1 结构

```c
typedef struct AK_SESSION AK_SESSION;   /* 值 = ((id & mask) << 2) | 0b10，不可解引用 */

typedef UINT64 AK_SESSION_ID;

typedef struct AK_SESSION_ENTRY {
    AK_SESSION_ID Id;
    struct AK_SESSION* Object;
    volatile LONG Refs;      /* 句柄表 1 + pin + 盘 entry 引用 */
    volatile LONG Retired;
    struct AK_SESSION_ENTRY* HashNext;
} AK_SESSION_ENTRY;
```

- `struct AK_SESSION` 继续是内部对象，字段基本不变；`DiskListHead` 是 `AK_DISK_ENTRY*`。
- 句柄表与盘表分开，桶数、编码、retire 线性化点保持一致。
- `Id == 0` 保留；`NULL` 为 `INVALID_PARAMETER`；未知/已 retire/错标签为 `NOT_FOUND`。

### 3.2 引用计数规则

1. `AkSessionHandleCreate`：`Refs=1`（表自身），插入 bucket。
2. `AkSessionLookupPin`：bucket 共享锁内“找到且未 retire”后 `Refs++`，释放 bucket 锁后返回 entry。
3. 盘 entry 创建：`AkSessionAddRef`（在 `LifecycleLock` 共享门内），盘 entry 释放时 `AkSessionReleaseEntry`。
4. `AkSessionReleaseEntry`：在 `session->PinLock` 内递减；降到 1 时唤醒 close；**不释放**。
5. `AkSessionRetireEntry`：bucket 独占锁内置 Retired、摘链；归还表引用；唤醒 close。
6. `AkSessionWaitForFinalRef`：在 `PinLock` + CV 上等 `Refs <= 1`。
7. close owner：等完后 destroy 资源、`AkFree(session)`、`AkFree(entry)`。

### 3.3 生命周期状态

- `AkOpen`：`Init → Starting → Running`，最后发布句柄。
- 正常操作：`Running`；盘注册要求 Running。
- `AkClose`：`Running/Broken → Closing → (sweep/retire) → Closed → destroy/free`。
- `AkRemoveAllDisks` 不改变会话 Lifecycle（仍 Running），只 retire 盘。
- `Broken` 可以由 heartbeat/协议失败进入；close 仍可正常执行。

### 3.4 线性化点

| 操作 | 线性化点 | 结果 |
|---|---|---|
| 宿主拿到会话句柄 | `AkSessionHandleCreate` 返回 | 之后任何 lookup 都能找到，直到 retire |
| 会话失效 | `AkSessionRetireEntry` 内置 `Retired=1` 并摘链 | 之后 lookup 一律 `NOT_FOUND` |
| 会话销毁 | `AkSessionWaitForFinalRef` 返回且 close 执行 destroy | 内存不可再访问 |
| 盘加入会话 | `AkSessionRegisterDiskEntry` 在 `Session.Lock` 内插链 | sweep 可见 |
| 盘离开会话 | `AkDiskRetireEntry` 内置 Retired + unlink | 新 lookup `NOT_FOUND` |
| close 与 create 互斥 | `LifecycleLock` 共享/独占 | create 要么完整成功、要么完整失败 |

---

## 4. 锁与等待顺序

### 4.1 现有锁

- `Session.Lock`：State/Stats/队列/transport 字段/链表（注册注销）/`NextTxId`。
- `Session.LifecycleLock`：共享 create/remove/notify/report；独占 RemoveAll/Close/会话销毁。
- `Session.PinLock` + `PinDrainCondition`：只保护会话 entry 引用计数递减与 close 等待（叶子锁）。
- `AK_SESSION_ENTRY` bucket 锁：句柄表查表/增删。
- `Disk.Lock`：盘 State/Stats/参数派生状态。
- `Disk.WriteTrackLock`：写事件链表。
- `AK_DISK_ENTRY` bucket 锁：盘句柄表。
- `AK_DISK_ENTRY.Refs`：原子计数，无锁。
- `AK_DISK.WaitStage*`、`HostCallbacks*`：原子探针。

### 4.2 固定层级（外 → 内）

```text
Session.LifecycleLock
  -> session entry bucket / disk entry bucket（只包住查表/增删）
  -> Session.Lock
  -> Disk.Lock
  -> Disk.WriteTrackLock
  -> Session.PinLock（叶子；只允许在其内做计数/CV，不再取任何锁）
```

补充约束：

1. `lookup+pin` 只持有 bucket 锁；拿到 pin 后**先释放 bucket 锁**，再取 `LifecycleLock`。因此不存在“bucket → LifecycleLock”的嵌套，不会与 retire 的 `LifecycleLock → bucket` 形成环。
2. `AkDiskRetireEntry` 的 bucket 锁必须先于 `AkSessionUnregisterDiskEntry` 的 `Session.Lock`；两者不能反过来。
3. `AkSessionReleaseEntry` 只取 `Session.PinLock`；任何在 `LifecycleLock`、`Session.Lock`、`Disk.Lock` 内调用它都是“外 → 叶子”，允许；反过来（持 PinLock 再取其他锁）禁止。
4. `AkSessionWaitForFinalRef` 必须在释放 `LifecycleLock` **之后**调用；它只持 `PinLock` 并阻塞，任何持门的调用者都不得进入。
5. close 的 destroy 必须在 `WaitForFinalRef` 之后、且不再持有任何 bucket/`Session.Lock` 时执行。
6. 回调路径（`disk_ctx`）不得进入任何会话锁；AppKernel 回调闸门与 worker join 独立于句柄表。

### 4.3 禁止的组合

- 持 `Session.PinLock` 时取 `Session.Lock` / `Disk.Lock` / bucket；
- 持 bucket 锁时取 `LifecycleLock`（必须先放 bucket 再取门）或调用任何会话/盘内部函数；
- 持 `LifecycleLock` 时等 `Refs` 归零；
- 持 `Disk.Lock` 时调 `AkSessionAcquireTransport` / `AkResponseQueuePush`（应先放盘锁）；
- 在 close 的 destroy 之后调用任何 `session->...`，包括日志。

### 4.4 与现有代码的对照

- 工作区 `AkDiskRemove` 的顺序是“`AkDiskLookupPin` → 取 `entry->Session` → 共享 `LifecycleLock` → 复查 Retired → `disk->Lock` → 放门 → `AkDiskUnpin`”，符合 4.2。
- `AkDiskCreate` 的顺序是“`AkSessionLookupPin` → 分配对象 → 共享 `LifecycleLock` → transport → `AkDiskHandleCreate`（AddRef）→ 注册 → worker → 协议 → out → 放门 → 释放 pin”，符合 4.2；但要注意 `AkDiskAbortCreate` 在放门之前 retire/free，而 `AkDiskRetireEntry` 可能触发 `AkDiskFreeEntry` → `AkSessionReleaseEntry`（取 `PinLock`）。这是“LifecycleLock → PinLock”，允许。
- `AkSessionClose` 的顺序是“lookup pin → 独占门 → ... → retire → 放门 → WaitForFinalRef → destroy”，符合 4.2；不要改成“持门等 pin”。

---

## 5. 会话生命期契约

### 5.1 基线的隐含假设

- 宿主保证“先 remove 所有盘，再 close”；close 不负责与盘 API 并发。
- `disk->Session` 可以直接解引用，因为会话一定活得比盘久。
- `AkClose` 返回即所有 `AK_DISK*` 已释放，宿主可以立即释放 `disk_ctx`/media。
- `AkRemoveAllDisks` 与单盘 remove 由同一把 `TeardownLock` 串行，调用方不得并发 close/remove。

### 5.2 句柄化后失效的假设

| 假设 | 句柄化后的现实 |
|---|---|
| 宿主不会再使用旧会话句柄 | retire 后 lookup 返回 `NOT_FOUND`，但旧值仍可能被传入；不再崩溃 |
| 会话一定比盘活得久 | 由盘 entry 的会话引用保证；不再依赖宿主顺序 |
| close 不会被并发调用 | 非 owner 会 pin 成功或 `NOT_FOUND`，不会 UAF；是否等销毁完成见 D3 |
| close 期间不能 create | 现在可以：create 先 pin；close 退化其后续步骤为 `DEVICE_NOT_READY`/`NOT_FOUND`（需文档确认，见 D4） |
| `disk_ctx` 与句柄同寿 | 两者独立；句柄 pin 可以延长盘对象内存，但不延长 `disk_ctx` 契约 |
| `AkClose` 返回即所有盘已释放 | 所有盘 entry 已 retire；对象内存可能因查询 pin 延迟回收；但 worker/回调已停止 |

### 5.3 `AkDisk` entry 如何持有会话引用

- 建盘在共享门内 `AkSessionAddRef`；盘 entry 只要还存在（包括被查询 pin 住），会话对象就不会销毁。
- close 的 `WaitForFinalRef` 会等待所有盘 entry 的会话引用归还；归还发生在 `AkDiskFreeEntry` 的最后一步。
- 因此 close 的 destroy 一定晚于所有盘 worker 的 join 和所有盘查询 pin 的归还（盘查询 pin 阻止盘 entry 释放，从而阻止会话引用归还）。

### 5.4 close 期间盘还在跑 I/O 怎么收口

1. close 先拿独占 `LifecycleLock`，等在进行的 create/remove/notify/report 退出门。
2. 置 `TransportReady=FALSE`（在 `Session.Lock` 下），让被挡住的 create 在拿到共享门后走 `DEVICE_NOT_READY` 失败路径。
3. 停心跳（SetEvent + CancelSynchronousIo + join）。
4. 发 REMOVE_ALL（重试到确定结果或 transport 不可用）。
5. sweep：对每个盘 `AkDiskTeardownEntry`（置 Closed、发停止信号、join worker、关回调闸门、等已进入回调、清事件链表、关 StopEvent）→ `AkDiskRetireEntry`（摘盘句柄表/会话链表）。
6. retire 会话 entry。
7. 释放独占门；等会话 `Refs==1`。
8. destroy 队列/StopEvent/ControlFile，free session/entry。

关键点：第 5 步的 join 没有超时（release）；第 7 步的等待没有超时；这两处都必须有唤醒来源（worker 退出、pin 归还）。

---

## 6. 公开入口的最终返回语义

### 6.1 错误码/返回矩阵

| 入口 | NULL | 失效/未知/错标签 | 会话 Closing/Closed 但句柄有效 | 进行中/其他 |
|---|---|---|---|---|
| `AkOpen` | `INVALID_PARAMETER`（params/out） | — | — | 版本 `NOT_SUPPORTED`；资源 `INSUFFICIENT_RESOURCES` |
| `AkClose` | 无操作 | 无操作（幂等） | 非 owner 归还 pin 返回 | owner 同步收口 |
| `AkRemoveAllDisks` | `INVALID_PARAMETER` | `NOT_FOUND` | `DEVICE_NOT_READY`（transport 已关） | REMOVE_ALL 失败按驱动状态返回 |
| `AkQuerySessionState/Stats` | `INVALID_PARAMETER`（out 为 NULL） | `NOT_FOUND` | 成功，返回 Closing/Closed 快照 | — |
| `AkWaitResponse/PollResponse` | 见 out 参数校验 | `NOT_FOUND`（推荐） | 唤醒后空队列/`NOT_FOUND` | 超时 `TIMEOUT`；空 `NO_MORE_ENTRIES` |
| `AkWaitSessionNotice/PollSessionNotice` | 同上 | `NOT_FOUND`（推荐） | 同上 | 同上 |
| `AkCreateDisk` | `INVALID_PARAMETER`（out 为 NULL） | `NOT_FOUND` | `DEVICE_NOT_READY` | 重复 target `ALREADY_EXISTS`；参数 `INVALID_PARAMETER` |
| `AkRemoveDisk` | `INVALID_PARAMETER` | `NOT_FOUND` | 盘尚未 retire 时按盘状态返回 `BUSY`/`NOT_FOUND` | 拆除中 `DEVICE_BUSY` |
| `AkNotifyDiskDataChanged` | `INVALID_PARAMETER` | `NOT_FOUND` | `DEVICE_NOT_READY` | 盘非 Running `DEVICE_NOT_READY` |
| `AkReportStagingAdopted` | `INVALID_PARAMETER` | `NOT_FOUND` | `DEVICE_NOT_READY` | 驱动状态按协议返回 |
| `AkQueryDiskState/Stats` | `INVALID_PARAMETER` | `NOT_FOUND` | 成功，返回 Removing/Closed | — |
| `AkQueryDiskWaitState` | `INVALID_PARAMETER` | `NOT_FOUND` | 成功或 try-lock `DEVICE_NOT_READY` | — |

### 6.2 失效句柄当前会发生什么

- `NULL`：所有入口显式检查并返回 `INVALID_PARAMETER`。
- 非零但从未分配/已 retire/错类型：解码失败或查表失败，返回 `NOT_FOUND`，不解引用。
- 非零且 entry 还在但对象正在 close：lookup 可能成功；入口按各自语义看到 Closing/Closed 或继续执行到共享门后失败。
- `AkClose`：`NULL`/失效都静默返回。

### 6.3 句柄化后每个入口应该返回什么

见 6.1。需要特别定稿的只有三处：

1. `AkWaitResponse/PollResponse/WaitSessionNotice/PollSessionNotice` 在失效句柄上返回 `NOT_FOUND` 还是 `NO_MORE_ENTRIES`（推荐 `NOT_FOUND`，让消费者退出）。
2. `AkCreateDisk`/`AkRemoveDisk`/Notify/Report 在“会话已 Closing 但句柄未 retire”时返回 `DEVICE_NOT_READY` 还是阻塞到 close 完成（推荐 `DEVICE_NOT_READY`，避免把调用者卡在关闭流程后面）。
3. `AkRemoveAllDisks` 在 close 已完成后返回 `DEVICE_NOT_READY` 还是 `NOT_FOUND`（推荐 `NOT_FOUND`，因为会话句柄已 retire；若 lookup 仍成功但 transport 关，则 `DEVICE_NOT_READY`，见 D9）。

---

## 7. 建议的接手顺序与验证

本节是给“接手实现”的自己看的断点，不是本轮执行内容。

1. **先确认并发代理结束**：`git status` 不再显示 `session.c/session.h/common/internal.h/disk/**` 的中间态；`CMakeLists.txt` 与 `windows/BackendRust/build.rs` 都包含 `src/disk/handle/handle.c` 与 `src/session/session_handle.c`。
2. **第一个构建门**：`cargo test --manifest-path windows/BackendRust/Cargo.toml`。它通过 `build.rs` 编译全部 AppKernel C 源，是发现缺文件/签名不一致最快的路径。先让这条命令通过，再谈行为。
3. **第二个构建门**：用 CMake 构建 AppKernel Debug 和 Release（x64）。当前仓库没有 AppKernel 单元测试；这一步至少保证 DLL 可链接。
4. **第一个代码动作**：把 `session_handle.c/h` 与 `session.c/internal.h` 的符号、成员、注释对齐；确认 `AkSessionReleaseEntry/AkSessionRetireEntry/AkSessionWaitForFinalRef` 的实现与本文 §3.2 一致；给 `session.h` 的裸 session 内部 API 加“必须已持有会话引用”的契约注释（或按 D6 改成 entry 参数）。
5. **第二个代码动作**：修 BackendRust 的 `remove_disk_runtime`：`NOT_FOUND` 视为成功并继续 `release_disk_media`；`DEVICE_BUSY` 保留重试；`remove_all` 的 `Err` 分支不得留下未释放 media。
6. **第三个代码动作**：统一文档（`AppKernel-SDK文档.md` §3/§6.2/§6.6/§6.7、`AppKernel设计文档.md` §4.1/§5.2/§9、`BackendRust-SDK文档.md`、`close-invariants.md`）。
7. **验收**：在 Layer3 probe 或新增 C 并发用例里覆盖 §2 的五条竞态；跑 rust-cli `test session-close-200`；跑 tauri 的 open/close 流程。

验证命令（实现阶段执行，本轮不跑）：

```powershell
# AppKernel DLL（x64，Debug/Release）
cmake -S windows/AppKernel -B build/appkernel -A x64
cmake --build build/appkernel --config Debug
cmake --build build/appkernel --config Release

# BackendRust（build.rs 会编译 AppKernel C 源）
cargo test --manifest-path windows/BackendRust/Cargo.toml

# rust-cli 相关
cargo test --manifest-path windows/rust-cli/Cargo.toml
cargo run --manifest-path windows/rust-cli/Cargo.toml -- test session-close-200
```

---

## 8. 决策点（需要人定夺）

### D1 会话句柄表是独立还是与盘共用
- 选项 A：独立 256 桶表（当前工作区形态）。
- 选项 B：与盘共用一张表，用标签位区分。
- 推荐：**A**。理由：会话与盘的 retire/释放节奏不同；独立表让 `AkSessionLookupPin` 不必扫盘 entry，锁竞争局部化；标签位已经能区分错类型。代价是两套同构代码，后续可抽公共 helper，但不要在本轮合并表。
- 冲突提示：如果另一个代理已经把两张表写成同一模块，保留其形态、只要求桶数与编码一致即可，不必强行拆开。

### D2 `AkOpen` 返回值编码与 0 值
- 选项 A：`(id << 2) | 0b10`，id 从 1 开始，0/NULL 无效（当前）。
- 选项 B：使用高位标签，让值看起来更像指针。
- 推荐：**A**。理由：低位标签实现简单、可与盘句柄共用解码逻辑；opaque 语义不要求像指针。必须在头文件写明“0 永远不是合法句柄”。

### D3 `AkClose` 的同步语义
- 选项 A：只有 close owner 同步到“所有 pin 归零 + 对象释放”；非 owner 并发 `AkClose` 归还 pin 后立即返回（当前）。
- 选项 B：所有 `AkClose` 调用者都等到销毁完成（需要额外的 close-complete 事件/引用，不能靠 entry 本身）。
- 推荐：**A + 文档强约束**。理由：BackendRust 已有 `close_gate` 保证单 owner；B 会让“第二个 close 持 pin 等 owner”与“owner 等 pin”互相等待，需要更复杂的完成对象。若产品要求任意宿主都能把 `AkClose` 当屏障，再考虑 B。

### D4 close 期间新请求 / 已有 pin 的处理
- 已有 pin：允许继续完成；close 等它们归还。
- 新 lookup（retire 后）：`NOT_FOUND`。
- 新 lookup（retire 前，即 Closing 窗口）：可以 pin，但入口必须看到 Closing：
  - create/remove/notify/report：`DEVICE_NOT_READY`（推荐）；
  - 查询：返回 Closing/Closed 快照；
  - RemoveAll：`DEVICE_NOT_READY`。
- 推荐：按上表实现，并在文档里把“Closing 窗口”定义清楚。不要允许新 create 在 close 期间成功（即使它 pin 住了会话），否则 close 的 sweep 与 create 的语义会互相纠缠。

### D5 是否保留任何 `AK_SESSION*` 可见性/兼容性
- 选项 A：保持现有 `AK_SESSION*` 签名，只把值语义改成 id；不新增导出，不允许宿主解引用（当前）。
- 选项 B：新增 `AkSessionHandle`/`AkSessionId` 类型或查询函数。
- 推荐：**A**。理由：源码/二进制兼容，BackendRust/Layer3 probe 不需要改类型；新增类型只会扩大 ABI。把 `AK_SESSION_STATE.SessionId` 与句柄 id 明确区分（前者是驱动会话号，后者是进程内句柄）。

### D6 内部裸 session API 的形态
- 选项 A：保留 `AK_SESSION*` 首参，文档写“必须是已 pin 的对象”，debug 加断言（当前）。
- 选项 B：改成 `AK_SESSION_ENTRY*` 或内部 `AK_SESSION_OBJECT*`，类型上杜绝宿主句柄误传。
- 推荐：**B**。理由：当前已有 `disk->Session` 裸指针，内部函数本来就可以接收对象指针；把 `session.h` 的 `AkSessionAcquireTransport/IsTransportAvailable/AllocateTxId/RegisterDiskEntry/UnregisterDiskEntry` 改成接收 `AK_SESSION* object` 并改名为 `AkSessionObject*`，或直接接收 entry，能防住未来误用。改动只在内部头文件与调用点。

### D7 盘 entry 是否继续持有会话引用
- 选项 A：继续持有（当前）。
- 选项 B：不持有，close 自己保证盘 entry 先释放。
- 推荐：**A**。理由：这是“盘查询 pin 可能让盘对象晚于 sweep 释放”的唯一保活手段；去掉后 close 无法安全 destroy transport/队列。

### D8 `Lifecycle = Closed` 的时机
- 选项 A：REMOVE_ALL 之后、sweep 之前置 Closed（当前）。
- 选项 B：sweep 与 retire 完成后再置 Closed；sweep 期间保持 Closing。
- 推荐：**B**。理由：A 会让宿主在 sweep 未完成时看到 `Closed` 且 `DiskCount > 0`，误判关闭完成；B 的语义更直观。代价是 `AkQuerySessionState` 在 sweep 期间返回 Closing，这与“close 进行中”一致。

### D9 close 完成后 `AkRemoveAllDisks` 的返回
- 选项 A：lookup 已 retire → `NOT_FOUND`（推荐）。
- 选项 B：lookup 仍成功但 transport 关 → `DEVICE_NOT_READY`（只在 retire 前窗口出现）。
- 推荐：**A 作为最终态**；窗口期 `DEVICE_NOT_READY` 可保留。两个状态都不得崩溃。

### D10 `AkWaitResponse`/notice 在失效句柄上的返回
- 选项 A：`NOT_FOUND`（推荐）。
- 选项 B：`NO_MORE_ENTRIES`。
- 推荐：**A**。理由：`NO_MORE_ENTRIES` 的语义是“队列暂时空”，宿主会继续轮询；`NOT_FOUND` 明确表示会话已关闭，消费者应退出。BackendRust 需要相应把 `NOT_FOUND` 从“致命错误”改成“干净退出”。

### D11 是否为会话 close 增加等待探针
- 选项 A：新增 `AK_SESSION_WAIT_STATE` + `AkQuerySessionWaitState`，覆盖 HeartbeatJoin / RemoveAllRetry / Sweep / PinDrain。
- 选项 B：只在日志里记录阶段时间戳，不扩 ABI。
- 推荐：**先 B，后评估 A**。理由：本轮约束是“AK_VERSION_BE 不动”，扩 ABI 会增加版本/兼容性负担；先用日志与 YDDR hold 复现。如果 close 卡住成为高频问题，再按 A 扩。
- 若另一个代理已经加了相关成员/探针，保留其形态并纳入本文档，不要删除。

### D12 `AK_VERSION_BE` 是否 bump
- 现状冲突：`AppKernel-SDK文档.md` 写“行为契约变化应当 bump”，但当前指令明确“`AK_VERSION_BE` 暂时不动”。
- 推荐：**按当前指令不动**；文档改为“行为变化已记录，版本号由发布统一决定”，不要在本轮实现里改 `yumedisk_proto.h`。这是本文档与 AK_DISK 文档 §5.8 的显式冲突，以本文档的当前指令为准。

### D13 BackendRust 的 `NOT_FOUND`/`BUSY` 与 `release_disk_media`
- 推荐：
  - `NOT_FOUND` = 已删除/已关闭，走成功清理，必须执行 `release_disk_media`、清 handle、摘 runtime；
  - `DEVICE_BUSY` = 进行中，保留 `removing` 标记并重试（rust-cli 的 `is_retryable_remove` 只对它重试）；
  - `AkClose` 之前必须确保所有 `remove_disk_runtime` 的 `release_disk_media` 已完成（当前 `removing` 闸门已经覆盖大部分；接手时补一个并发测试）。
- 理由：否则 close 会在 media 仍被另一个线程接管时 `discard_all_disk_runtime_state`，造成数据丢失/所有权错乱。

### D14 构建清单的归属
- 推荐：`windows/AppKernel/CMakeLists.txt` 与 `windows/BackendRust/build.rs` 必须在同一个提交里同时更新；新增 C 文件时两处都加。CMake 当前已含 `disk/handle/handle.c` 与 `session/session_handle.c`，`build.rs` 仍缺，接手第一步就修。
- 理由：这是当前唯一确定的构建阻断项。

### D15 32 位支持
- 推荐：**x64-only**，保留两个 handle 模块的编译期断言；文档明确“32 位构建直接失败”，不提供 generation/slot 回退。理由：64 位 id 无法放进 32 位指针，做回退会引入 ABA 风险且没有产品需求。

### D16 另一个代理已写形态与本文设计的冲突处理
- `ActiveRefs` 成员曾在 `internal.h` 出现后又消失：不要恢复；以 `AK_SESSION_ENTRY.Refs` 为唯一账本。
- `session_handle.c` 曾在快照中短暂缺失、后又出现：接手时以文件最终内容为准，不按本文档的瞬时描述重写。
- 若另一个代理把 `AkSessionReleaseEntry` 改成“最后一个释放者负责 free”，与本文档“close 持有最终引用并负责 free”冲突：**保留 close 负责 free 的形态**，因为非 owner close/查询可能在任何线程归还 pin，最后由 close 统一销毁队列/transport 更容易证明。若它已经改成通用 refcount 释放，则必须保证 close 的 destroy 在最后一个 release 之前完成（否则队列/transport 生命周期更复杂）。

---

## 9. 在飞改动清单（AK_DISK 代理留下的东西）

> 本节记录审计快照时看到的、由并发代理写入的会话侧/盘侧改动。它可能不完整、可能编译不过；接手时按“已有什么/还缺什么”核对，不要重做已完成部分。

### 9.1 已改过的文件与内容

| 文件 | 观察到的改动 | 状态判断 |
|---|---|---|
| `windows/AppKernel/include/appkernel.h` | 会话/盘 opaque 注释改为 64 位 id；`AkClose` 改为 owner/幂等/等 pin 的契约；`AkRemoveAllDisks`、`AkQuerySessionState/Stats`、`AkWait/Poll*`、`AkCreateDisk`、`AkRemoveDisk`、Notify/Report、Query 注释更新 | 基本完整；§6.2 的 create 并发段与实现冲突 |
| `windows/AppKernel/src/common/internal.h` | `AK_SESSION.TeardownLock` → `LifecycleLock`；`DiskListHead` → `AK_DISK_ENTRY*`；新增 `PinLock` + `PinDrainCondition`；删除 `AK_DISK.RegisteredInSession/SessionNext`；`AkDiskTeardown*` → `AkDiskTeardownEntry`；新增 `struct AK_DISK_ENTRY` 前置声明 | 基本完整；曾出现又删除 `ActiveRefs`，不要恢复 |
| `windows/AppKernel/src/session/session.h` | 注释改为“参数是句柄”；`AkSessionRegisterDisk` → `AkSessionRegisterDiskEntry`；`AkSessionUnregisterDisk` → `AkSessionUnregisterDiskEntry`；删除 `AkSessionIsDiskRegistered` | 完整；裸 session 内部 API 仍在 |
| `windows/AppKernel/src/session/session.c` | `AkSessionOpen` 最后 `AkSessionHandleCreate` 发布；`AkSessionClose` lookup+pin/独占门/停心跳/REMOVE_ALL/置 Closed/两次唤醒/sweep/retire/放门/等 pin/destroy/free；新增 `AkSessionSweepDisksLocked`、`AkSessionDestroy`（open 失败）；RemoveAll 独占门；Query/Stats lookup+pin；注册/注销改为 entry | 主线完整；D3/D8/D9 待定；裸 session 内部函数未改 |
| `windows/AppKernel/src/session/session_handle.h` | 新增 `AK_SESSION_ID`、`AK_SESSION_ENTRY`、`AkSessionHandleCreate/LookupPin/AddRef/ReleaseEntry/RetireEntry/WaitForFinalRef/HandleFromEntry`；注释描述 refs 组成与编码 | 完整；实现文件曾短暂缺失，快照时已存在 |
| `windows/AppKernel/src/session/session_handle.c` | 新增 256 桶表、`INIT_ONCE`、单调 id、标签 `0b10`、lookup/pin、retire、`PinLock` 递减/唤醒、等待 `Refs<=1` | 完整（快照 09:22-09:24 间在重写，内容以最终为准） |
| `windows/AppKernel/src/disk/handle/handle.h/.c` | 新增盘句柄表、`AK_DISK_ENTRY`、`SessionEntry` 引用、`AkDiskLookupPin/Unpin/RetireEntry/HandleFromEntry`；释放顺序为 free object/entry 后 release session | 完整；依赖 `session_handle.h` |
| `windows/AppKernel/src/disk/lifecycle/lifecycle.c` | 全部公开入口改为 lookup+pin；create 持共享门；remove 先 pin 再门再复查 retired；teardown 改为 entry；abort 路径；QueryWaitState pin 后 try-lock | 主线完整 |
| `windows/AppKernel/src/disk/state/state.c` | `AkDiskPrepareNotifyDataChanged` 改为返回 `disk->Session` + target；注释说明调用方持有盘 pin 与共享门；记录失败仍裸写 `disk->Session` | 部分；裸 session 外泄可再收敛 |
| `windows/AppKernel/src/event/event.c` | `AkResponseWait/Poll`、`AkSessionNoticeWait/Poll` 改为 `AkSessionLookupPin` + `AkSessionReleaseEntry`；队列 push 仍接收裸 session | 公开入口完整；内部 push 未改 |
| `windows/AppKernel/src/disk/disk.h` | 注释改为句柄；删除 `AkDiskDestroyDetached` | 完整 |
| `windows/AppKernel/CMakeLists.txt` | 加入 `src/disk/handle/handle.c`、`src/session/session_handle.c` | 完整 |
| `windows/BackendRust/src/runtime/disks.rs` / `tests.rs` | create_gate 内读 session（B6 修复）；新增回归测试；remove 仍把非 SUCCESS 统一当失败 | 部分；NOT_FOUND 语义待改 |
| `windows/AppKernel/AppKernel-SDK文档.md` | §2/§6.1/§6.3/§6.4 已改；§6.2 还写“不得与 create 并发、session 未句柄化”；§3 还写“应 bump 版本” | 部分；需统一 |
| `windows/AppKernel/AppKernel设计文档.md` | §4.1 盘句柄化；明确“`AK_SESSION*` 仍是裸指针”；§9 写了盘并发规则 | 部分；会话侧未更新 |

### 9.2 还缺/半成品（接手直接从这里开始）

1. `windows/BackendRust/build.rs` 缺 `src/disk/handle/handle.c`、`src/session/session_handle.c` 及对应 `rerun-if-changed`。这是确定会断的构建点。
2. `session.h` 的裸 session 内部 API 没有契约注释/类型保护（D6）。
3. `session.c` 的 `AkSessionClose` 在 sweep 前置 `Closed`（D8）；非 owner close 提前返回（D3）；close 完成后 RemoveAll 的返回未定稿（D9）。
4. `session.c` 的 `AkSessionDestroy` 名字容易被误用为已发布会话的销毁入口；建议改名或加断言（T7）。
5. `disk/state/state.c` 的 `AkDiskPrepareNotifyDataChanged` 把裸 `disk->Session` 返回给调用方；建议改为内部取 transport 快照，或加“仅在盘 pin + 共享门期间有效”的注释（D4）。
6. `event.c` 的 Wait/Poll 已经 pin，但 `AkResponseQueuePush`/`AkSessionNoticeQueuePush` 仍接收裸 session；这些是内部调用，保留可以，但需要在头文件写明“调用方必须持有会话引用”（S8）。
7. BackendRust 的 `remove_disk_runtime`/`remove_all` 未处理 `NOT_FOUND`；`dispatch.rs` 把 `NOT_FOUND` 当致命错误；`query_open_session_state` 把 `NOT_FOUND` 当 `query-failed`（B8/B7/B6）。
8. 文档三处矛盾：SDK §6.2、设计文档 §4.1/§9、SDK §3 的版本 bump（T2/T3/D12）。
9. 没有会话 close 的等待探针/预算（G2/G3/D11）。
10. 没有 C 侧并发回归用例（T1）。
11. `windows/BackendRust/src/appkernel.rs` 没有 `AkRemoveAllDisks` 声明（当前未用，B1）。
12. 快照中 `internal.h` 的 `ActiveRefs` 成员曾出现又删除；以 `AK_SESSION_ENTRY.Refs` 为准，不要恢复（D16）。

### 9.3 接手第一步（具体到函数）

1. 打开 `windows/BackendRust/build.rs`，把 `handle.c`/`session_handle.c` 加进 `rerun-if-changed` 与 `cc::Build::files`；保存后先跑 `cargo test --manifest-path windows/BackendRust/Cargo.toml`，让 C 侧编译错误全部暴露。
2. 打开 `windows/AppKernel/src/session/session_handle.c`，核对 `AkSessionLookupPin`/`AkSessionReleaseEntry`/`AkSessionRetireEntry`/`AkSessionWaitForFinalRef` 与 §3.2 一致；确认 `PinLock` 只在递减/等待里使用。
3. 打开 `windows/AppKernel/src/session/session.c` 的 `AkSessionClose`，按 D8 调整 `Lifecycle=Closed` 的时机；按 D3 决定非 owner 行为；确认两次 `SetEvent` 都在释放独占门之前。
4. 打开 `windows/BackendRust/src/runtime/disks.rs` 的 `remove_disk_runtime`，把 `NOT_FOUND` 改成成功路径（继续 `release_disk_media`/清 handle/摘 runtime），`DEVICE_BUSY` 保留 `RemoveFailed` 重试；再改 `remove_all_managed_disks_internal` 的 `Err` 分支。
5. 打开 `windows/rust-cli/src/cli/test/mod.rs` 的 `is_retryable_remove`，确认 `NOT_FOUND` 不被当作可重试；如有需要，增加“已删除”分支。
6. 最后统一文档（T2/T3/T4/B12），再补 Layer3 probe 的并发用例（T1）。

---

## 10. 与 AK_DISK 文档的交叉引用

### 10.1 重复/重叠部分

| 主题 | AK_DISK 文档位置 | 本文档位置 | 以哪份为准 |
|---|---|---|---|
| 句柄表、id 编码、pin/retire 通用模型 | §3.1-3.6 | §3 | AK_DISK 文档为通用模型；会话标签/独立表以本文档为准 |
| 会话级 `LifecycleLock`、create/remove/sweep 线性化 | §3.4-3.5 | §4/§5 | 本文档（会话侧语义更完整） |
| `AkClose` 与 create 的并发 | §3.5 末尾（说 close 无法证明、需要 session 句柄化）、§5.2 | §5.4、D4 | **本文档**：会话句柄化后 create/close 可以安全并发；AK_DISK 文档的那段是“盘句柄表单独落地时”的限制 |
| `AK_SESSION` 是否句柄化 | §5.2（列为待定） | 全文 | 本文档：已决定做 |
| 版本号 | §4.5/§5.8（建议 bump） | D12 | **本文档/当前指令**：暂时不动 |
| 32 位 | §5.3（选项） | D15 | 本文档：x64-only |
| 锁顺序 | §3.4 | §4 | 本文档补 `PinLock/CV` 与会话桶 |
| BackendRust `NOT_FOUND`/`BUSY` | §4.3（R7、Q12） | B8/B13/D13 | 本文档补会话 close 与 `release_disk_media` 的约束 |
| 诊断/预算 | §4.3（R1/R2） | G2/G3/G4 | 本文档补会话维度 |
| 文档更新清单 | §4.8 | T2/T3/T4/T5 | 两者合并；会话段落以本文档为准 |

### 10.2 明确冲突

1. **`AkClose` 不得与 `AkCreateDisk` 并发**：`AppKernel-SDK文档.md` §6.2、`AppKernel设计文档.md` §9、AK_DISK 文档 §3.5 末尾都保留了这个限制。按当前工作区实现（create 先 pin 会话、close 独占门、create 在门内看 transport），该限制已经不必要。本文档 §5.4/D4 为准；文档必须改写。
2. **版本号**：AK_DISK 文档与 SDK §3 建议 bump；当前指令不动。D12 为准。
3. **`AK_SESSION*` 是否仍是裸指针**：`AppKernel设计文档.md` §4.1/§9 仍这么写；工作区代码已经句柄化。T3 为准。
4. **`AkClose` 非 owner 提前返回**：头文件注释已经写“并发 close 的其他调用者可能在实际销毁完成前返回”，但设计文档没有展开。D3 为准。
5. **`AkQuerySessionState` 在 close 期间看到 `Closed` 但盘未清空**：当前实现（D8 选项 A）与“返回即关闭完成”的直觉冲突；D8 推荐 B。

---

## 附录 A：`AK_SESSION*` 关键出现点速查（按符号，不按行号）

```text
AppKernel 公开：
  include/appkernel.h: typedef AK_SESSION; AkOpen; AkClose; AkRemoveAllDisks;
    AkQuerySessionState/Stats; AkWaitResponse/PollResponse;
    AkWaitSessionNotice/PollSessionNotice; AkCreateDisk(session,...)

AppKernel 会话内部：
  src/common/internal.h: struct AK_SESSION; AK_DISK.Session
  src/session/session.h: AkSessionOpen; AkSessionClose; AkSessionRemoveAllDisks;
    AkSessionQueryState/Stats; AkSessionAcquireTransport;
    AkSessionIsTransportAvailable; AkSessionAllocateTxId;
    AkSessionRegisterDiskEntry; AkSessionUnregisterDiskEntry
  src/session/session.c: AkSessionLog; AkSessionRecordCommandFailure/ProtocolFailure;
    AkSessionSetBroken; AkSessionSnapshotTransport; AkSessionHeartbeatThreadProc;
    AkSessionDestroyLocked; AkSessionSweepDisksLocked; AkSessionStopHeartbeat;
    AkSessionDestroy; AkSessionOpen; AkSessionClose; AkSessionRemoveAllDisksObject;
    AkSessionRemoveAllDisks; AkSessionQueryState/Stats;
    AkSessionAcquireTransport/IsTransportAvailable/AllocateTxId;
    AkSessionRegisterDiskEntry/UnregisterDiskEntry
  src/session/session_handle.h/.c: AK_SESSION_ENTRY; AkSessionHandleCreate;
    AkSessionLookupPin; AkSessionAddRef; AkSessionReleaseEntry;
    AkSessionRetireEntry; AkSessionWaitForFinalRef; AkSessionHandleFromEntry

AppKernel 盘侧使用会话：
  src/disk/handle/handle.h/.c: AK_DISK_ENTRY.Session/SessionEntry;
    AkDiskHandleCreate (AkSessionAddRef); AkDiskFreeEntry (AkSessionReleaseEntry)
  src/disk/lifecycle/lifecycle.c: AkDiskCreate (lookup+pin, shared gate);
    AkDiskRemove (entry->Session, shared gate); AkDiskNotifyDataChanged;
    AkDiskReportStagingAdopted; AkDiskQueryState/Stats/WaitState
  src/disk/state/state.c: AkDiskRecordCommandFailure/ProtocolFailure;
    AkDiskPrepareNotifyDataChanged
  src/disk/event/event.c: AkDiskEventWorkerThreadProc (disk->Session)
  src/disk/read/worker/worker.c / write/worker/worker.c: transport/tx id
  src/disk/read/batch/batch.c / write/slot/batch.c: AkSessionAllocateTxId
  src/disk/write/track/track.c: AkResponseQueuePush(disk->Session)

AppKernel 事件队列：
  src/event/event.h/.c: AkResponseQueueInitialize/Destroy/Push; AkResponseWait/Poll;
    AkSessionNoticeQueueInitialize/Destroy/Push/PushBroken;
    AkSessionNoticeWait/Poll

BackendRust：
  src/appkernel.rs: struct AkSession; AkOpen/AkClose/AkQuerySessionState/Stats/
    AkWaitResponse/AkPollResponse/AkWaitSessionNotice/AkPollSessionNotice
  src/runtime/model.rs: Inner.session
  src/runtime/lifecycle.rs: open/close_inner/query_open_session_state
  src/runtime/dispatch.rs: run_signal_loop
  src/runtime/diagnostics.rs: session try_lock + queries
  src/runtime/disks.rs: try_create_managed_disk/remove_disk_runtime/
    remove_all_managed_disks_internal
  build.rs: AppKernel C 源清单（缺 handle.c）

宿主/测试：
  windows/Layer3AppKernelProbe/Layer3AppKernelProbe.cpp
  windows/rust-cli/src/cli/host/mod.rs; src/cli/test/mod.rs
  windows/tauri-client/src-tauri/src/backend/app_session_service.rs;
    src/workflow/backend_runtime/mod.rs; src/state/client_state.rs

文档：
  windows/AppKernel/AppKernel-SDK文档.md（§2/§3/§6.1-6.7/§7.1/§11/§13/§14）
  windows/AppKernel/AppKernel设计文档.md（§4.1/§5.2/§9）
  windows/BackendRust/BackendRust-SDK文档.md
  docs/protocols/driver-app/close-invariants.md
  windows/yddr/product/src/budget.rs
```

## 附录 B：本文档与实现断点的对应关系

| 断点 | 文档位置 | 接手动作 |
|---|---|---|
| 构建清单缺文件 | B11/D14/§9.2 | 先改 `windows/BackendRust/build.rs` |
| 会话 close 语义未定 | A3/L5/L11/D3/D8/D9 | 先定 D3/D8/D9，再改 `AkSessionClose` |
| 内部裸 session API | S8/D4/D6 | 加契约或改 entry 参数 |
| BackendRust NOT_FOUND | B8/B9/B13/D13 | 改 `remove_disk_runtime`/`remove_all` |
| 文档矛盾 | T2/T3/T4/B12 | 最后统一改写 |
| 诊断盲区 | G2/G3/G4/D11 | 先日志，后评估 ABI |

---

## 11. 实现结果（2026-12-06）

AK_DISK 代理结束并留下可编译的会话句柄化实现后，本轮按本文档的断点完成了收口。以下记录实际落地内容与复核结论，供后续审计对照。

### 11.1 已修复

| 编号 | 问题 | 处理 |
|---|---|---|
| H1 | notify/report 取 `LifecycleLock` 共享门，与 close 的独占门 + worker join 形成死锁环 | `AkDiskNotifyDataChanged` / `AkDiskReportStagingAdopted` 不再取会话门，只依赖盘 pin、盘 entry 的会话引用、`Running`/retired 复查；`internal.h`、SDK §6.2/§8.5、设计文档 §9、`close-invariants.md` §5 同步改写 |
| H2 | `AkDiskRetireEntry` / `AkSessionRetireEntry` 在 CAS 之外无条件递减引用，重复 retire 会多减 | 两处都改为只在 CAS 成功（第一次 retire）分支里摘链、注销、递减；重复 retire 完全无副作用 |
| H3 | `AkSessionClose` 在独占门内裸读 `State.Lifecycle` | 改为在 `session->Lock` 共享下读取 `already_closing` |
| H5 | BackendRust 把 `NOT_FOUND` 当失败，dispatch 把 `NOT_FOUND` 当致命错误 | `remove_disk_runtime` 把 `NOT_FOUND` 按“已移除”继续 `release_disk_media`；`remove_all` 跟随；dispatch 的 response/notice/wait 遇到 `NOT_FOUND` 干净退出；diagnostics 与 `query_open_session_state` 把 `NOT_FOUND` 映射为已关闭；notify 的 `NOT_FOUND` 按 no-op 收口；rust-cli 的 `is_retryable_remove` 注释明确 `NOT_FOUND` 不重试 |
| H6 | 盘链表“看似两把保护锁” | 明确 `Session.Lock` 是链表数据锁；`LifecycleLock` 独占门是更强的生命周期条件，sweep 遍历不需要再取 `Session.Lock`。`internal.h`、`session.h` 已写死 |
| H7 | `DiskRemoved` 事件在句柄 retire 之前发出，宿主收到事件时还能查询到 Running/Removing | `AkDiskRemove` 改为先 `AkDiskRetireEntry` 再发事件；remove 自己的 pin 保证对象和会话在发事件时有效 |
| 构建 | `BackendRust/build.rs` 缺两个新增 C 文件 | 补 `disk/handle/handle.c`、`session/session_handle.c` 及 `rerun-if-changed`；CMake 已包含 |

### 11.2 明确保留/待定

- **H4（非 owner close）**：保留“只有 close owner 等引用排空；并发/重复 `AkClose` 归还 pin 后返回”的语义。`BackendRust` 的 `close_gate` 保证只有一个 owner，因此其 `close()` 返回仍然等于“worker 已停、`release_disk_media` 已完成、句柄已失效”。SDK 已写明 `LogCtx` 生命周期。
- **H8（会话级探针）**：本轮不新增 `AkQuerySessionWaitState`，避免扩展 ABI；release 无界等待仍靠日志与 YDDR hold 定位。若后续新增，按 H8 的建议在结构里带 session id / disk id，避免多盘场景无法关联。
- **T1（C 侧并发测试）**：仓库仍没有 AppKernel 单元测试或并发回归宿主；本轮用 BackendRust 49 个测试 + CMake Debug/Release 构建 + rust-cli 70 个测试覆盖编译与现有行为，§2 的五条竞态还没有自动化用例。
- **决策 D8（Closed 时机）**：实现仍沿用“REMOVE_ALL 之后、sweep 之前置 Closed”。本轮没有改语义，只在文档里记录“查询可能看到 Closed 且 DiskCount > 0”；若要改为 sweep 后置 Closed，需要单独评估宿主行为。
- **决策 D2/D9/D10/D12**：按推荐值落地或保持现状；`AK_VERSION_BE` 未改。

### 11.3 验证

```text
cmake -S windows/AppKernel -B build/appkernel -A x64
cmake --build build/appkernel --config Debug     -> AppKernel.dll
cmake --build build/appkernel --config Release   -> AppKernel.dll
cargo test --manifest-path windows/BackendRust/Cargo.toml   -> 49 passed
cargo test --manifest-path windows/rust-cli/Cargo.toml      -> 70 passed
cargo check --manifest-path windows/tauri-client/src-tauri/Cargo.toml -> ok
```

编译告警只剩既有 C4819（源文件 UTF-8 与中文代码页）和 `disk/write/slot/batch.c` 的未使用参数 C4100，不是本轮引入。

```
