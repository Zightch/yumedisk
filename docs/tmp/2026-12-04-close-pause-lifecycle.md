# 关闭、暂停与生命周期收口（当前待办）

## 目标要求

- 关闭和删盘路径不再出现“下层保留对象、上层继续释放”的 use-after-free。
- 建盘、删盘、系统移除和关闭清扫共用同一套 per-target 生命周期栅栏；清扫一次取全部 target 的栅栏，取不到就释放已取的并返回 BUSY 或重试，不带着半套栅栏执行。
- 写路径的宿主回调全部纳入停机闸门；归还资源的回调必须执行并计入活动数，不能因为闸门关闭而跳过。
- 网络盘的数据处置只分两类：**安全删除**（文件资源管理器弹出、Windows 托盘“安全删除硬件”）走 `StopPending` / `AdoptStagingAck`；**非安全删除**（应用“拔出”按钮、意外拔出、失效清理、确认后的退出）一律按 Discard 处理。本地盘没有远端接管，不使用这两个口径。
- 退出确认同时统计缓存中的盘和同步中的盘，不再只统计 `Syncing`。
- 暂停协议只定义两个方向在什么时候停止发送、什么时候恢复；不把排空预算和队列实现写进协议边。实现上预暂停请求继续执行并扣住 ack，删除不准确的 `WaitSessionIdle`。
- 缓存默认值只保留一个来源，`dirty_scan_interval` 的生效值统一为 100ms。
- 本轮不处理 VDI 日志恢复；该问题已归档到 `docs/tmp/archive/2026-12-04-vdi-journal-recovery/`。

## 当前现状

- `YumeDiskSCSI` 的 `DiskHandleRemoveAllDisks` 不取 `LifecycleBusy`；`CreateDisk`、`RemoveDisk` 和系统 PnP/LUN 移除各自取 per-target 栅栏。`adapter.c` 使用 `StorSynchronizeFullDuplex`，`HwStartIo` 不是串行的，清扫和建盘可以交错。
- `DiskDeactivateTarget` 会清掉 `EjectPending`；flush worker 发现 target 已不可见时，会把正在等待的弹出 SRB 直接按成功完成，不交付 `StopPending`，也不等 `AdoptStagingAck`。
- `AppKernel` 的读路径和事件路径调用 `AkDiskEnterHostCallback`，写路径的 `write_target`、`stage_write`、`acquire_write_slot_buffer`、`release_write_slot_buffer`、`release_write_targets` 都没有登记。
- `AkDiskStopWorkersBounded` 在 join 超时后置 `Abandoned` 并保留盘对象；`BackendRust` 的 `remove_all_managed_disks_internal(closing=true)` 在 `AkRemoveDisk` 非成功时仍然释放 media、删除 runtime。
- `TargetRemoved` 的清理路径使用 `remove_managed_disk_with_media`（Adopt）；安全删除走 `START STOP UNIT(LoEj=1)` → `StopPending` → `AdoptStagingAck`；应用“拔出”按钮使用冷拔 Discard。退出确认只统计 `DiskRuntimeStatus::Syncing`，没有统计 `cache_busy` 和 `pending_write_fragments`。
- 服务端 `SessionPause` 先 `SetSessionPaused`，再 `WaitSessionIdle`，最后 `dataPlane.Pause`。`WaitSessionIdle` 只看调度器的 `pending` / `activeReads` / `activeWrite`，不统计读循环已经准入、还在 `data` 通道里的帧；这些帧随后走到 `BeginIO` 会被 `record.Paused` 拒绝为 0x1204。
- 协议文档 `client-gateway.md#sessionpause` 和 `gateway-storer.md` 把“接收端先排空、排空预算、0x1205 排空超时”写成了协议规则。
- `NetworkCacheDefaults::default()` 的 `dirty_scan_interval` 是 50ms，`Cache::new` 的 `normalize_config` 把它抬到 100ms；`cache-SDK文档.md` 的默认值表仍写 50ms。

### 为什么前几次没有修好

- 修复都落在症状出现的那一层：实例号、清扫快照、代次隔离都是在清扫和建盘已经交错之后做事后跳过，没有把两个入口放进同一个互斥机制。每次只是把“误伤新盘”换成“旧 owner 没人收”，窗口转移而没有消失。
- 每次只补一个入口：生命周期栅栏覆盖 `CreateDisk`、`RemoveDisk` 和系统移除，偏偏清扫不在里面；宿主回调闸门覆盖读和事件，写路径不在里面；暂停修的是“等什么”，但准入计数和调度器队列仍是两本账。修补的入口和被遗漏的入口始终不在同一张图上。
- 上下层对超时的解释相反：下层 join 超时后保留盘对象，上层看到非成功仍然释放 media 和 runtime。前几轮改的是释放的位置和入口，没有回答“超时之后谁拥有这个对象”。
- 验收不可执行：没有固定的并发交错、超时注入和故障恢复用例。修复后跑的是普通功能回归，通过不能证明窗口已经关闭；下一轮换一种时序又能复现，于是同一类问题反复出现。
- 文档和实现分叉：协议边写“接收端排空、排空预算”，项目文档写“两个 pause 持有者”；缓存默认值有两份表，第三轮和第四轮各改一个数。文档没有成为实现的单一说明，修复时也容易只改一边。

## 工作内容

1. **补齐写路径的宿主回调闸门。**
   - 普通入口：`write_target`、`stage_write`、`acquire_write_slot_buffer` 在闸门关闭时返回失败，不进入宿主。
   - 必须执行入口：`release_write_slot_buffer`、`release_write_targets` 即使闸门关闭也执行，但登记 `HostCallbacksActive`，让停机等待能等到它们。
   - 停机的等待顺序保持“发停止信号 → 第一次 join → 关闸门 → 等回调归零 → 第二次 join”。

2. **把 SCSI 清扫改成取全部 per-target 栅栏。**
   - 新增 all-or-nothing 的取全部栅栏：按 target 逐个 TryAcquire，任一失败就释放已经取得的全部栅栏并返回 BUSY。
   - `DiskHandleRemoveAllDisks` 在快照实例、停 target、完成 pending、清队列的整个过程中持有全部栅栏。
   - 不新增全局作业槽；`CreateDisk`、`RemoveDisk`、系统 PnP/LUN 移除继续只取各自的 per-target 栅栏。
   - KMDF 关闭 owner 在清扫返回 BUSY 时重试，不能把 BUSY 当成功继续拆句柄。debug 重试受关闭预算约束，release 无限重试。

3. **收口 BackendRust 关闭路径的释放语义。**
   - `remove_all_managed_disks_internal(closing=true)` 在 `AkRemoveDisk` 非成功时不再调用 `release_disk_media`，不再从 runtime 表里删除该盘。
   - 保留 `AkRemoveDisk` 的超时路径：下层保留盘对象，上层也保留 runtime 和 media，留到进程退出回收。
   - `close_inner` 末尾的 `discard_all_disk_runtime_state` 不能把上面保留的盘又释放掉；它只清理已经成功移除的 runtime。
   - 安全删除路径使用 Adopt；非安全删除路径统一使用 Discard。不再使用“正常删盘”“正常拔出”这类会把应用“拔出”按钮混进 Adopt 的说法。

4. **统一数据处置路径。**
   - `TargetRemoved` 清理遇到 `Syncing` 继续保留并排空；其他状态的 `TargetRemoved` 改成冷拔 Discard。
   - `detach_managed_disk_if_mounted` 和 `invalidate_runtime_by_key` 使用同一个 Discard 入口，不再在失效清理里尝试 Adopt。
   - 非安全删除里的应用“拔出”按钮保持冷拔 Discard；安全删除的 `StopPending` / `AdoptStagingAck` 保持不变。
   - 退出确认统计所有管理的盘的 `has_unflushed_writes`（`cache_busy || pending_write_fragments > 0`）；确认后退出路径使用 Discard。

5. **重写暂停协议并同步实现。**
   - 协议边只写规则：客户端发出 `SessionPause` 后不再发新的读写；服务端发出成功响应后不再发读写 ack；成功响应到达即 S→C 已暂停；pause 之前发出的读写不会被 pause 失败，响应可以早于 pauseack，也可以扣到 resume 之后；`0x1204` 只用于 pause 之后才到达的读写。
   - 删除 `SessionPause` 的排空预算和 `0x1205` 排空超时；`0x1205` 只保留 `CompactRenegotiate` 在 Active 状态的含义。
   - 服务端读循环在分类到 pause 帧时置“pause 已见”，之后的 data 帧才拒绝；之前的帧带 `admittedBeforePause` 继续执行。`Paused` 不再让 `BeginIO` 拒绝已准入的预暂停任务。
   - 删除服务端 pause 路径的 `WaitSessionIdle`；writer 只负责扣住该 session 的 ack，pauseack 不等待调度器空闲。
   - gateway → storer 那一跳按同一规则处理：gateway 对 client 是服务端，对 storer 是客户端，两个方向都要有准入标记和 writer gate。
   - 实现细节写回 `docs/projects/server/network.md` 和 `docs/projects/tauri-client/network.md`，协议边只留规则和索引。

6. **缓存默认值收成一个来源。**
   - `NetworkCacheDefaults::default()` 的 `dirty_scan_interval` 改成 100ms。
   - 保留 `normalize_config` 的 100ms 下限，因为 CLI 的 `scan` 参数仍允许传入更小值；它属于边界约束，不是第二个默认值。
   - `cache-SDK文档.md` 和 `docs/projects/cache/runtime-constraints.md` 只保留一张默认值表，写“默认 100ms，小于 100ms 按 100ms”。

## 实现细节

### 写路径闸门

- 在 `windows/AppKernel/src/disk/state/state.c` 增加必须执行入口，例如 `AkDiskEnterHostCallbackMustRun`：先 `InterlockedIncrement(&HostCallbacksActive)`，不检查 `HostCallbacksBlocked`，调用方在返回后统一 `AkDiskLeaveHostCallback`。
- `windows/AppKernel/src/disk/write/slot/stage.c`：
  - `write_target`、`acquire_write_slot_buffer`、`stage_write` 外层使用普通入口；入口返回 FALSE 时按失败返回，不调用宿主。
  - `release_write_slot_buffer` 使用必须执行入口。
- `windows/AppKernel/src/disk/write/slot/batch.c`：`release_write_targets` 使用必须执行入口。
- `AkDiskHostCallbacksIdle` 不需要改；必须执行入口也会增减 `HostCallbacksActive`，所以停机会等到归还动作完成。
- `AkDiskStopWorkersBounded` 保持现有顺序和预算；本项不改上层释放逻辑。

### SCSI 生命周期栅栏

- 在 `windows/YumeDiskSCSI/YumeDiskSCSI/core/protocol.c` 增加“取全部 / 释放全部”：
  - 取全部按 `YUMEDISK_MIN_TARGET_ID..YUMEDISK_MAX_USABLE_TARGET_ID` 逐个 `InterlockedCompareExchange(&Disk.LifecycleBusy, 1, 0)`。
  - 任一失败时反向释放已经取得的栅栏，返回 FALSE；调用方返回 `STATUS_DEVICE_BUSY`。
  - 释放全部只清当前清扫拿到的那些 target，不碰其他 target。
- `DiskHandleRemoveAllDisks` 的调用顺序改为：
  1. 取全部栅栏；
  2. 快照 `Instances`；
  3. 逐个 `DiskDeactivateTarget`；
  4. 逐个 `DiskCompleteTargetPending`；
  5. `DiskFreeQueuedStateForInstances`；
  6. 释放全部栅栏。
- 清扫期间系统 PnP/LUN 移除拿不到栅栏时会跳过结算并返回成功；清扫会结算这些 target，关闭场景下不补发 `TargetRemoved`。如果清扫在 `EjectPending` 的 target 上 `DiskDeactivateTarget`，flush worker 按现有逻辑直接把弹出 SRB 按成功完成，应用显示未挂载；这是用户已确认接受的数据丢失语义，本轮不改。
- KMDF `ControlSendSessionCleanupBounded` 外层增加重试：`STATUS_DEVICE_BUSY` 时在关闭预算内重发；debug 超过 `CTRL_SESSION_CLOSE_BUDGET_MS` 记录 `CtrlCloseFaultTimeout / CtrlCloseStageCleanupSend`，release 继续等待。

### BackendRust 关闭释放

- `windows/BackendRust/src/runtime/disks.rs` 的 `remove_all_managed_disks_internal`：
  - `AkRemoveDisk` 非成功且 `closing` 时记录日志并继续处理下一块盘，但当前这块盘不 `release_disk_media`、不加入 `removed_target_ids`。
  - `ok` 保持 false；函数返回值不再用 `ok || closing` 把失败伪装成成功。
- `discard_all_disk_runtime_state`：
  - 只对 `lifecycle.handle == 0`（已经成功移除）的 runtime 清表和释放 media。
  - `lifecycle.handle != 0` 的盘保持 runtime 和 media，不 take、不 drop；进程退出交给系统回收。
  - 退出时只对这些保留的 media 调用 `discard_pending()`，让阻塞在网络上的 worker 醒来，但不提前释放 media 和 runtime。
  - `disk_responses`、`disk_events`、`session_notices` 等纯宿主队列可以清空，它们不持有下层对象。

### 数据处置

- `windows/tauri-client/src-tauri/src/network/cleanup.rs`：
  - `invalidate_runtime_by_key` 遇到 `Syncing` 继续跳过；
  - 其他状态统一调用 `cold_eject_managed_disk_with_media`；
  - `detach_managed_disk_if_mounted` 同样走冷拔入口。
- `windows/tauri-client/src-tauri/src/lib.rs` 的退出确认：
  - 用 `has_unflushed_writes(&snapshot)` 统计所有管理的盘；
  - 文案同时说明“缓存中”和“同步中”的盘会被丢弃。
- 非安全删除里的应用“拔出”按钮（`eject_network_disk`）保持冷拔；安全删除的 `StopPending` 路径不改。

### 暂停协议与实现

- `docs/protocols/network/client-gateway.md#sessionpause`：
  - 删除“接收端先排空……排空预算……0x1205”三段；
  - 写入方向性规则和 pause 前后请求的处理规则；
  - 错误表里 `0x1205` 只保留 `CompactRenegotiate` 在 Active 状态的含义，`0x1204` 改成“pause 之后才到达的 ReadAt / WriteAt”；
  - `docs/protocols/network/README.md` 的暂停索引同步到新规则，不再引用排空超时。
- `docs/protocols/network/gateway-storer.md`：
  - 删除 5 秒/4 秒排空预算和 storer 排空段落；
  - 写入同一跳的 client/server 规则。
- `docs/projects/server/network.md`：
  - 改写“pause 状态有两个持有者”一段：`Record.Paused` 只拦读循环的新准入，writer 的 `pausedSessions` 扣住该 session 的 normal 输出；
  - 写入 `admittedBeforePause` 的处理和 `WaitSessionIdle` 的删除；
  - 保留队列容量、worker 数和发送优先级等实现事实。
- `docs/projects/tauri-client/network.md`：
  - 写明 `io_gate.pause()` 只等编码段，暂停帧发送后由 writer gate 扣住已经排队的 data；
  - 写明重协商前把排队的写请求改回 raw，跨 pause 的帧仍按旧版本处理。
- 服务端 `server/internal/sessionio`：
  - 读循环在分类到 `SessionPause` 时设置该 session 的 pause 标记；此后准入的 data 帧标记为“暂停后”，之前的帧标记为 `admittedBeforePause`。
  - 调度器把标记传给 handler；预暂停任务不检查 `Record.Paused`，暂停后任务返回 0x1204。
  - `handleSessionPause` 只设置 writer gate，然后返回成功响应；删除 `WaitSessionIdle` 和超时回滚分支。
  - gateway 的转发路径按同样方式在读循环设置标记，确保 pause 不会跳过已经转发的 data。

### 缓存默认值

- `cache/src/config.rs`：`NetworkCacheDefaults::default().dirty_scan_interval` 改为 `Duration::from_millis(100)`。
- `cache/src/cache/mod.rs` 的 `MIN_DIRTY_SCAN_INTERVAL` 和 `normalize_config` 保留。
- 文档只保留一张表，默认值和下限写在同一行说明里。

## 测试工作

- **写路径闸门**：
  - 用慢介质或测试钩子让 `stage_write` / `write_target` 停在宿主回调里，触发 `AkRemoveDisk`；确认停机等待会等到回调返回，`HostCallbacksActive` 归零，`release_write_targets` 的 `direct_writes` 回到 0。
  - debug 构建下重复拆盘/挂载，确认不再出现写路径的 UAF 或残留计数。
- **SCSI 清扫**：
  - 并发执行 `CreateDisk` 和 `RemoveAllDisks` 压测，多个 target 交错；确认清扫要么拿到全部栅栏，要么返回 BUSY 后重试成功；结束后所有 pending 计数为 0，没有 target 被新盘清掉旧 owner。
  - 清扫期间触发 PnP remove / surprise removal，确认系统侧返回成功、驱动不挂死、应用侧状态符合“关闭即放弃”。
  - 清扫期间触发安全删除，确认 Windows 看到弹出成功、应用显示未挂载，关闭不被弹出 ack 卡住。
- **BackendRust 关闭释放**：
  - 用慢宿主回调或测试钩子卡住写 worker，制造 `AkRemoveDisk` 的 join 超时；确认关闭路径不释放该盘的 media/runtime，`discard_all_disk_runtime_state` 也不会把它提前释放。
  - 进程退出时确认保留盘的 media 收到 `discard_pending()`，阻塞中的 worker 能退出，进程可以结束。
  - 正常关闭路径确认 `remove_all_managed_disks_internal` 不再把非成功当成功。
- **数据处置**：
  - 安全删除：确认走 `StopPending` / `AdoptStagingAck`，runtime 进入 `Syncing` 并排空。
  - 非安全删除（应用“拔出”、意外拔出、失效清理、确认后的退出）：确认走 Discard，不等待远端。
  - 退出确认：构造一个 `Mounted` 且有 `cache_busy` 的盘，确认退出提示出现；确认后退出不等待网络。
- **暂停协议**：
  - 在 `data` 通道里积压超过 64 帧时发 `SessionPause`；确认预暂停请求不被 0x1204 拒绝，pause 到 resume 之间没有 data 请求或读写 ack。
  - 暂停期间发 `CompactRenegotiate`；确认排队的读响应被改写成 raw，resume 后客户端能正确解码。
  - gateway → storer 链路重复同样的检查，确认 pause 不会跳过已经转发的 data。
  - 确认 `SessionPause` 不再返回 0x1205；`CompactRenegotiate` 在 Active 状态仍然返回 0x1205。
- **缓存默认值**：
  - 单测覆盖默认 100ms、配置 20ms 被抬到 100ms、`Cache::config()` 返回 100ms。
  - 检查 SDK 文档和 runtime-constraints 文档只有一张默认值表。
- **回归**：
  - debug 和 release 各跑一轮关闭/挂载/拔出的长稳；debug 不触发 `YDCF` / `YDCS`，release 不出现关闭硬挂。
  - 保留归档 TODO 中尚未执行的 release 硬挂确认和 200 轮长稳，不在本轮重复定义。

## 开发原则

1. **极简核心原则**：不新增全局作业槽、不新增第二套生命周期状态机；清扫直接复用现有 per-target 栅栏。暂停实现不新增队列或等待机制，只补准入标记。本轮不引入新的抽象层。
2. **激进更新原则**：直接删除 `WaitSessionIdle`、`0x1205` 的排空含义和重复的缓存默认值表；不为旧协议或旧实现保留兼容分支。协议边改写后，项目文档同步切换到新说法。
3. **单一来源原则**：生命周期同步只保留 per-target 栅栏一个持有者；暂停状态只保留“读循环准入”和“writer 输出”两个职责明确的点，`BeginIO` 不再拒绝已准入的预暂停任务；缓存默认值只在 `NetworkCacheDefaults` 定义一次。
4. **边界检查原则**：生命周期栅栏在 SCSI 命令入口集中检查；暂停的准入判断放在读循环入口，不在调度器或 handler 里重复兜底；退出确认在退出入口统一统计。
5. **结构重构与层次依赖原则**：改动留在现有 `session`、`control`、`write/slot`、`cleanup` 组件内，不新增中转层；协议规则归 `protocols/network`，实现策略归 `projects/server` 和 `projects/tauri-client`。
6. **删除优先原则**：删除 `WaitSessionIdle`、`0x1205` 的排空分支、`cleanup` 里的 Adopt 兜底和 SDK 文档的旧默认值表。每增加一个判断，先确认不能用删除旧分支解决。
7. **测试覆盖原则**：本轮修改涉及并发、超时、故障恢复和协议时序，测试必须覆盖清扫与建盘交错、写回调停机、`AkRemoveDisk` 超时、安全删除与关闭交错、暂停前后帧和跨重协商。只跑 happy path 不算完成。
8. **文档跟随实现原则**：协议文档、项目文档和缓存文档与代码同一次提交更新；不保留“旧排空语义”或“结构体 50ms / 生效 100ms”的过渡说法。
9. **语言风格原则**：文档和注释沿用现有术语（per-target 栅栏、准入、扣住、清扫、冷拔）；每条写清执行者、动作和可观察结果，不用比喻词替代具体流程。协议边只写方向和时序，不写队列实现。
