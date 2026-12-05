# 关闭、暂停与生命周期收口（当前待办）

第五轮审计条目的映射见 [`第五轮审计工作.md`](./第五轮审计工作.md)。

2026-12-04：工作内容 1-7 的代码已落地，构建与既有单测结果见
[`docs/progress/2026-12-04.md`](../progress/2026-12-04.md)；故障注入、VM 驱动验证和
pause 积压回归仍未执行。同日按设计评审核对了文档与实现，修了 KMDF `ReturnCode`、
AppKernel 拆卸锁、`REMOVE_ALL` 重试、BackendRust `creating` 和 CLI 缓存下限；
gateway→storer 跨跳 pause、compact 版本等已在 2026-12-05 按讨论结果落地，见“定夺落地”一节；TIMEOUT 出口和 release 调用模型仍保持“不返回”的选择。

## 目标要求

- 从驱动到介质的每一层只回答一个问题：**我返回时，我拥有的资源是否已经确定不会再被使用？不能确定就不返回。**
- 写路径的宿主回调全部进入停机闸门；`AkRemoveDisk` 返回后，宿主不会再收到任何使用 `disk_ctx` 的回调。
- `AkRemoveDisk` 只在 target 确定不存在或不可达后释放 `AK_DISK` 并返回；不能确定就重试，不返回 TIMEOUT 保留态。会话不可用时本地对象照常释放，SCSI 里可能残留的 target 由 KMDF 关闭句柄触发的 file-cleanup sweep 清理。
- `AkClose` 只用于受控关闭：要么回收全部盘后返回，要么不返回；不再出现“部分盘释放、部分盘保留、宿主不知道”的状态。进程退出路径不调用 `AkClose`，按 Discard 直接结束。
- SCSI 的建盘、删盘、系统移除和关闭清扫共用 per-target 生命周期栅栏；清扫一次取全部栅栏，all-or-nothing。
- BackendRust 只保留一个拆除 owner；`AkRemoveDisk` 返回后无条件释放 media 和 runtime，不再按 `closing`、`handle` 或返回值做二次判断。
- 网络盘的数据处置只分两类：**安全删除**（文件资源管理器弹出、Windows 托盘“安全删除硬件”）走 `StopPending` / `AdoptStagingAck`；**非安全删除**（应用“拔出”按钮、意外拔出、失效清理、确认后的退出）一律 Discard。
- 退出确认同时统计缓存中的盘和同步中的盘。
- 暂停协议只定义两个方向在什么时候停止发送、什么时候恢复；实现上预暂停请求继续执行并扣住 ack，删除不准确的 `WaitSessionIdle`。
- 缓存默认值只保留一个来源，`dirty_scan_interval` 的生效值统一为 100ms。
- 本轮不处理 VDI 日志恢复；该问题已归档到 `docs/tmp/archive/2026-12-04-vdi-journal-recovery/`。

### 从驱动到介质的归属链

单盘删除：

```text
BackendRust:
  原子取走 handle，标记 runtime 正在拆除，拒绝新写
  -> AkRemoveDisk

AppKernel:
  标记 Removing
  通知 worker 停止（只发停止信号，不在这里 join）
  重试 REMOVE_DISK 直到拿到确定结果
  等 worker 全部退出（debug 预算，release 无限）
  发 DiskRemoved 事件，Status 只作诊断
  释放 AK_DISK，返回

BackendRust:
  无条件释放 media、清 runtime
```

会话关闭（受控关闭，不是进程退出）：

```text
BackendRust:
  closing 置位，停新写、停提交线程
  按退出/关闭口径拆除所有盘（Discard）
  -> AkClose

KMDF:
  Active -> Closing，拒绝新命令
  等在途控制命令归零、等 slot 归零
  发 RemoveAllDisks（close flag）

SCSI:
  取全部 target 栅栏
  停所有 target、完成 pending、清 session
  all-or-nothing，取不到就重试

AppKernel:
  等所有 worker 退出，释放所有 AK_DISK
  不能全部释放就不返回

BackendRust:
  释放剩余 media/runtime
```

安全删除和非安全删除不走这条单盘 `AkRemoveDisk` 链：安全删除走 `StopPending` / `AdoptStagingAck` 后进入 `Syncing` 排空；非安全删除走 Discard。

## 实施后现状（2026-12-04）

- `DiskHandleRemoveAllDisks` 先 all-or-nothing 取全部可用 target 的生命周期栅栏，再置 Closing、快照实例、停 target、完成 pending、清队列；`CreateDisk`、`RemoveDisk`、系统 PnP/LUN 移除和清扫共用同一批 per-target 栅栏。
- `DiskHandleRemoveDisk` 只有提交前错误：`STATUS_DEVICE_BUSY`、`STATUS_NOT_FOUND`、`STATUS_INVALID_PARAMETER`；`DiskDeactivateTarget` 成功后强制完成 pending 并返回成功。
- `AkRemoveDisk` 置 `Removing` 后先发 worker 停止信号，再重试 `REMOVE_DISK` 到确定结果：`SUCCESS`/`NOT_FOUND` 完成，`BUSY`/`DELETE_PENDING`/超时/取消/`UNSUCCESSFUL` 在会话仍可用时退避重试，`INVALID_PARAMETER`/`SHARING_VIOLATION` 按宿主 bug 处理；会话不可用时按 target 不可达收口。拿到确定结果后停 worker、发事件、释放 `AK_DISK` 并统一返回成功。
- `AK_SESSION.TeardownLock` 串行化单盘删除、会话级 `RemoveAllDisks` 和 `AkSessionDestroy`；会话 sweep 不会释放另一个线程正在重试的盘。
- `AkClose` 和 `AkSessionRemoveAllDisks` 的 `REMOVE_ALL` 与单盘删除共用同一组可重试状态；会话不可用时由 KMDF 关闭句柄触发的 file-cleanup sweep 兜底清理 SCSI target。
- worker 停机只有“全部退出”和“不返回”两种结果：debug 第一次 join 超时只关闸并等回调归零，第二次 join 仍超时记录后 `DebugBreak`；release 无限 join。`Abandoned` 和保留盘对象的路径已删除。
- `BackendRust` 的 runtime 有 `creating` 和 `removing` 两个状态；建盘与 `close()` 用 `create_gate` 串行，选 target、存在检查、插表在同一把 map 锁内完成；`AkRemoveDisk` 返回后无条件清 handle、释放 media、按 Arc 身份摘除 runtime。
- 写路径的 `write_target`、`stage_write`、`acquire_write_slot_buffer` 走停机闸门；`release_write_slot_buffer`、`release_write_targets` 走必须执行入口。
- 安全删除走 `StopPending` / `AdoptStagingAck`；应用拔出、删除、失效清理和确认后的退出走 Discard。tauri 退出确认统计 `has_unflushed_writes` 和 `Syncing`；rust-cli 与 tauri 同口径。
- `NetworkMedia::drain_for_release`：Discard 直接成功；Adopt 必须有可用会话并真正排空，会话不可用时返回 false。
- 服务端读循环按帧读入顺序产生 `Frame.AdmittedBeforePause`；`BeginIO` 只拒绝暂停后到达的请求；`WaitSessionIdle`、`PauseDrainTimeout` 和 pause 的 `0x1205` 已删除。
- `NetworkCacheDefaults::default().dirty_scan_interval` 是 100ms，文档只保留一张默认值表；CLI 的 `scan`/`ttl` 在解析时按 100ms 下限保存，显示值与生效值一致。
- KMDF 关闭清扫从 `SRB_IO_CONTROL.ReturnCode` 读取命令结果；SCSI 的 `SrbStatus` 仍是 `SUCCESS`，不读 `ReturnCode` 会把 BUSY 当成功。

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

2. **收口 SCSI 的 per-target 生命周期栅栏和 `RemoveDisk` 语义。**
   - 新增 all-or-nothing 的取全部栅栏：按 target 逐个 TryAcquire，任一失败就释放已经取得的全部栅栏并返回 BUSY。
   - `DiskHandleRemoveAllDisks` 在快照实例、停 target、完成 pending、清队列的整个过程中持有全部栅栏。
   - KMDF 关闭 owner 在清扫返回 BUSY 时重试：debug 受关闭预算约束，超时留下快照并 bugcheck；release 无限重试，不能把 BUSY 当成功继续拆句柄。清扫状态从 `SRB_IO_CONTROL.ReturnCode` 读取，不能只看 `IoStatus.Status`，因为 SCSI 的 `SrbStatus` 始终是 `SUCCESS`。
   - `DiskHandleRemoveDisk` 保持“提交前检查、提交后必成功”：`BUSY`、`NOT_FOUND`、`INVALID_PARAMETER` 都不改变 target 状态；一旦 deactivate 成功，强制完成 pending 并返回成功。
   - 不再新增全局作业槽；`CreateDisk`、`RemoveDisk`、系统 PnP/LUN 移除继续只取各自的 per-target 栅栏。

3. **把 `AkRemoveDisk` 和 `AkClose` 改成确定性返回。**
   - `AkRemoveDisk` 只在拿到确定结果后释放盘对象：`SUCCESS` / `NOT_FOUND` 表示 target 已不存在或不可达；`BUSY`、`DELETE_PENDING`、超时、取消、`UNSUCCESSFUL` 在会话仍可用时退避重试；会话不可用时按 target 不可达收口。`INVALID_PARAMETER` / `SHARING_VIOLATION` 按宿主 bug 处理，debug fail-fast，release 记录后收口。
   - worker 停机只有“全部退出”和“不返回”两种结果；debug 第一次 join 超时只关闸并等回调归零，第二次 join 仍超时记录后 `DebugBreak`；release 无限等待。
   - 删除 `Abandoned`、`AkDiskIsAbandoned`、`already_closed + Abandoned` 重试分支，以及 `AkDiskTeardown`、`AkDiskDestroy` 的 FALSE 返回；两者都改成“停 worker 成功就释放，停不下来就不返回”。
   - `AkClose` 改成 all-or-nothing：要么所有 worker 退出、所有盘释放后返回，要么不返回。`REMOVE_ALL` 本身按单盘删除的同一组状态重试；会话不可用时由 KMDF 关闭句柄的 file-cleanup sweep 兜底。
   - `AK_SESSION` 增加拆卸锁，单盘删除、`AkSessionRemoveAllDisks`、`AkSessionDestroy` 共用，sweep 不释放另一个线程正在重试的盘。

4. **把 BackendRust 收成一个拆除 owner。**
   - 每个 runtime 增加 `creating` 和 `removing` 状态；`remove_managed_disk_with` 在锁内置位 `removing`，第二个调用者等到标记复位后按当前 handle 判断，不重复调用 `AkRemoveDisk`。
   - `try_create_managed_disk` 的选 target、存在检查、插表使用同一把 map 锁；`create_gate` 让建盘与受控 `close()` 串行，close 不会看到“已插表但还没有 handle”的 runtime。
   - `remove_managed_disk_with` 和 `remove_all_managed_disks_internal` 合并成同一个实现，只保留 disposition 差异。
   - `AkRemoveDisk` 返回后无条件清 handle、释放 media、删除 runtime；不再有 `closing=true` 的特殊分支。
   - 删除 `discard_all_disk_runtime_state` 的保留分支和 `ok || closing`。
   - 单盘拆除开始时置 runtime 的 `removing` 标志，`stage_write` / `write_target` 拒绝新写；`creating` 期间快照显示 `creating`，删除返回 `disk-creating`。
   - `BackendContext::Drop` 不再调用受控 `close()`；进程退出路径停信号线程、丢弃 commit sender、不 join 提交线程、不关闭 AppKernel session，并有意泄漏 `Inner`，避免析构仍被 worker 引用的 media 和 DiskRuntime。受控 `close()` 只由显式关闭命令调用。

5. **统一数据处置路径。**
   - 安全删除保持 `StopPending` / `AdoptStagingAck`；`TargetRemoved` 清理遇到 `Syncing` 继续保留并排空，其他状态改成冷拔 Discard。
   - 应用“拔出”按钮、删除磁盘、失效清理和确认后的退出保持冷拔 Discard；rust-cli 的删盘、reaper 和退出与 tauri 同口径。
   - 退出确认统计所有管理的盘的 `has_unflushed_writes`，并额外统计 runtime store 里的 `Syncing`；确认后退出路径使用 Discard。
   - 退出确认统计所有管理的盘的 `has_unflushed_writes`；确认后退出路径使用 Discard。
   - `NetworkMedia::drain_for_release` 删除“会话不可用也算排空”的 fallback：Adopt 必须有可用会话并真正排空；Discard 明确丢弃。
   - 同步修正 `BackendRust-SDK文档.md` 和 `types.rs` 注释：只有冷拔、应用拔出和确认后的退出是 Discard；安全删除是 Adopt。

6. **重写暂停协议并同步实现。**
   - 协议边只写规则：客户端发出 `SessionPause` 后不再发新的读写；服务端发出成功响应后不再发读写 ack；成功响应到达即 S→C 已暂停；pause 之前发出的读写不会被 pause 失败，响应可以早于 pauseack，也可以扣到 resume 之后；`0x1204` 只用于 pause 之后才到达的读写。
   - 删除 `SessionPause` 的排空预算和 `0x1205` 排空超时；`0x1205` 只保留 `CompactRenegotiate` 在 Active 状态的含义。
   - 服务端读循环在分类到 pause 帧时置“pause 已见”，之后的 data 帧才拒绝；之前的帧带 `admittedBeforePause` 继续执行。`Paused` 不再让 `BeginIO` 拒绝已准入的预暂停任务。
   - 删除服务端 pause 路径的 `WaitSessionIdle`；writer 只负责扣住该 session 的 ack，pauseack 不等待调度器空闲。
   - gateway → storer 那一跳按同一规则处理：gateway 对 client 是服务端，对 storer 是客户端，两个方向都要有准入标记和 writer gate。
   - 实现细节写回 `docs/projects/server/network.md` 和 `docs/projects/tauri-client/network.md`，协议边只留规则和索引。

7. **缓存默认值收成一个来源。**
   - `NetworkCacheDefaults::default()` 的 `dirty_scan_interval` 改成 100ms。
   - 保留 `normalize_config` 的 100ms 下限；CLI 的 `scan` / `ttl` 在解析时也按 100ms 下限保存，显示值与生效值一致。
   - 默认值表只保留在 `cache/cache-SDK文档.md`；`docs/projects/cache/runtime-constraints.md` 引用同一组值，不再单独维护第二份。写“默认 100ms，小于 100ms 按 100ms”。

## 实现细节

### 写路径闸门

- 在 `windows/AppKernel/src/disk/state/state.c` 增加必须执行入口，例如 `AkDiskEnterHostCallbackMustRun`：先 `InterlockedIncrement(&HostCallbacksActive)`，不检查 `HostCallbacksBlocked`，调用方在返回后统一 `AkDiskLeaveHostCallback`。
- `windows/AppKernel/src/disk/write/slot/stage.c`：
  - `write_target`、`acquire_write_slot_buffer`、`stage_write` 外层使用普通入口；入口返回 FALSE 时按失败返回，不调用宿主。
  - `release_write_slot_buffer` 使用必须执行入口。
- `windows/AppKernel/src/disk/write/slot/batch.c`：`release_write_targets` 使用必须执行入口。
- `AkDiskHostCallbacksIdle` 不需要改；必须执行入口也会增减 `HostCallbacksActive`，所以停机会等到归还动作完成。
- `AkDiskStopWorkers` 改成“停机只有成功或不返回”：debug 第一次 join 超时只关宿主回调闸门、等已经进入的回调归零，第二次 join 仍超时记录快照并 `DebugBreak`；release 无限 join。`AkRemoveDisk` 只在 `REMOVE_DISK` 拿到确定结果后才调用它；不能在 target 还在时先 join worker，否则 worker 等 SCSI 完成、SCSI 等 target 拆除，双方互相等。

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
- `DiskHandleRemoveDisk` 保持提交前检查：栅栏拿不到返回 `STATUS_DEVICE_BUSY`，target 不可见返回 `STATUS_NOT_FOUND`，参数非法返回 `STATUS_INVALID_PARAMETER`；`DiskDeactivateTarget` 成功后不再返回错误。
- KMDF `ControlSendSessionCleanupBounded` 外层增加 BUSY 重试：`STATUS_DEVICE_BUSY` 时在关闭预算内重发；debug 超过 `CTRL_SESSION_CLOSE_BUDGET_MS` 记录故障快照并 bugcheck，release 无限重试。命令结果必须从 `SRB_IO_CONTROL.ReturnCode` 读取，因为 SCSI 完成 IOCTL 时把 `SrbStatus` 固定为 `SRB_STATUS_SUCCESS`。
- 清扫期间系统 PnP/LUN 移除拿不到栅栏时会跳过结算并返回成功；清扫会结算这些 target，关闭场景下不补发 `TargetRemoved`。如果清扫在 `EjectPending` 的 target 上 `DiskDeactivateTarget`，flush worker 按现有逻辑直接把弹出 SRB 按成功完成，应用显示未挂载；这是用户已确认接受的数据丢失语义，本轮不改。

### `AkRemoveDisk` / `AkClose`

- `AkDiskRemove` 的目标流程：
  1. 取会话拆卸锁，再锁内置 `Removing`；已经是 `Removing` 或 `Closed` 时释放两把锁并返回 `AK_STATUS_DEVICE_BUSY`。删除 `already_closed` 直接返回成功的分支。
  2. 通知 worker 停止（只发停止信号，不在这里 join；target 还在时必须先让 REMOVE_DISK 完成 pending，worker 才可能退出）。
  3. 取 transport；失败时按会话不可用处理，直接进入第 6 步，按 target 不可达收口。
  4. 循环调用 `AkProtocolRemoveDisk`：
     - `SUCCESS`：完成；
     - `NOT_FOUND`：按成功完成；
     - `DEVICE_BUSY`、`DELETE_PENDING`、`TIMEOUT`、IOCTL 取消、`UNSUCCESSFUL`：会话仍可用时退避重试；
     - 会话已经不可用：按 target 不可达收口；
     - `INVALID_PARAMETER` / `SHARING_VIOLATION`：按宿主 bug 处理，debug 触发 fail-fast；release 记录后按不可达收口。
  5. 发 `DiskRemoved` 事件，`Status` 只作诊断。
  6. 走 `AkDiskTeardown`：停 worker（debug 预算，release 无限），成功停 worker 后释放盘对象。
  7. 释放会话拆卸锁，统一返回 `AK_STATUS_SUCCESS`。
- `AK_SESSION.TeardownLock` 同时保护 `AkSessionRemoveAllDisks` 和 `AkSessionDestroy`；会话 sweep 先等在拆的盘收尾，再销毁本地盘。
- `AkSessionClose` 和 `AkSessionRemoveAllDisks` 的 `REMOVE_ALL` 使用与单盘删除相同的可重试状态；会话不可用时返回最后一次错误，由 KMDF 关闭句柄触发的 file-cleanup sweep 清理 SCSI target。
- 删除 `AkDiskIsAbandoned`、`Abandoned` 字段、`already_closed + Abandoned` 分支。
- `AkDiskTeardown` 和 `AkDiskDestroy` 都改成“停 worker 成功就释放，停不下来就不返回”：删除 FALSE 返回、`Abandoned` 置位和保留盘对象的分支。`AkDiskCreate` 的失败路径也遵守同一规则。
- `AkSessionDestroy` 改成 all-or-nothing：先对所有残留盘完成停机，再统一释放；任何一个停不下来就 debug 触发 fail-fast、release 挂起，不在循环里先释放前面的盘、再保留 session。
- `AkSessionRemoveAllDisks` 同步删除 `abandoned` 标志；所有盘 teardown 完成后返回成功，不再把部分残留当超时上报。
- `AkClose` 保持 `void`，但契约改成“返回即所有盘已回收；不能回收就不返回”。同步更新 `windows/AppKernel/AppKernel-SDK文档.md` 的 `AkRemoveDisk` / `AkClose` 后置条件。

### BackendRust 单一拆除

- `windows/BackendRust/src/runtime/model.rs`：
  - `DiskLifecycleState` 增加 `creating: bool` 和 `removing: bool`；
  - `stage_write` / `write_target` 在该 runtime 的 `removing` 为真时拒绝新写。
- `windows/BackendRust/src/runtime/disks.rs`：
  - `try_create_managed_disk` 的选 target、存在检查、插表在同一把 `disk_runtimes` 锁内完成；失败方只删除自己插入的 `Arc`，不按 `target_id` 反向删除；
  - 建盘持有 `create_gate` 从插表到 `AkCreateDisk` 返回；插表时置 `creating`，成功后清掉，快照显示 `creating`；
  - `remove_managed_disk_with` 在 runtime 写锁内置位 `removing`；第二个调用者等待标记复位后按当前 handle 判断，不重复调用 `AkRemoveDisk`；
  - `remove_all_managed_disks_internal` 只做快照，然后逐个调用同一个 `remove_managed_disk_with`；不再单独维护 `removed_target_ids` 和 `ok || closing`；
  - `AkRemoveDisk` 返回后无条件清 handle、`release_disk_media(disposition)`、按 Arc 身份摘除 runtime；
  - 删除 `discard_all_disk_runtime_state` 的 `handle != 0` 保留分支；`close_inner` 在 `AkClose` 返回后只清宿主侧队列。
- `windows/BackendRust/src/runtime/lifecycle.rs`：
  - 受控关闭的 `close_inner` 先置 `closing`、取 `create_gate`，再对所有盘使用 Discard，最后调用 `AkClose`；
  - 进程退出路径不调用 `AkClose`：停信号线程、丢弃 commit sender、不 join 提交线程、不关闭 session，并有意泄漏 `Inner`；
  - `open()` 进入 `CloseGate` 检查 `Closing` / `Closed`，不能把 phase 无条件写回 `Idle`。

### 数据处置

- `windows/tauri-client/src-tauri/src/network/cleanup.rs`：
  - `invalidate_runtime_by_key` 遇到 `Syncing` 继续跳过；
  - 其他状态统一调用 `cold_eject_managed_disk_with_media`；
  - `detach_managed_disk_if_mounted` 同样走冷拔入口。
- `windows/rust-cli/src/cli/host/disk.rs` 与 `mod.rs`：
  - `remove_disk`、`remove_all_disks_for_shutdown` 使用冷拔 Discard；
  - 退出不等待 flush，与 tauri 同口径。
- `windows/tauri-client/src-tauri/src/lib.rs` 的退出确认：
  - 用 `has_unflushed_writes(&snapshot)` 统计所有管理的盘；
  - 额外统计 runtime store 里的 `Syncing`，覆盖已经从 Backend 摘掉、仍在同步的盘；
  - 文案同时说明“缓存中”和“同步中”的盘会被丢弃。
- `windows/host-media/src/network/media.rs` 的 `drain_for_release`：
  - `Discard` 直接标记排空并销毁 cache；
  - `Adopt` 必须有可用会话并真正 `flush_and_wait`；会话不可用时返回未排空，不能把 `adopted.pending()==0` 当排空成功。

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
- **SCSI 栅栏与 RemoveDisk**：
  - 并发执行 `CreateDisk` 和 `RemoveAllDisks` 压测，多个 target 交错；确认清扫要么拿到全部栅栏，要么返回 BUSY 后重试成功；结束后所有 pending 计数为 0。
  - 让一个 target 的栅栏被 CreateDisk 或 PnP 占据，再发 `RemoveDisk`；确认返回 BUSY、不改变 target、不释放本地对象；重试后成功。
  - 对已不存在的 target 发 `RemoveDisk`，确认返回 NOT_FOUND 并当作成功处理。
  - 在关闭会话期间发 `RemoveDisk`，确认 DELETE_PENDING 后由 close sweep 收口，不提前释放。
- **`AkRemoveDisk` / `AkClose`**：
  - 用测试钩子卡住写 worker，制造 worker 停不下来；debug 构建确认第一次 join 超时只关闸并等回调，第二次仍超时才 fail-fast，release 构建确认挂起而不是 UAF 或提前释放。
  - 注入 `REMOVE_DISK` 超时/协议错误，确认 `AkRemoveDisk` 幂等重试，直到 target 确定不存在或会话不可用。
  - 关闭会话时让部分 worker 停不下来，确认 `AkClose` 不返回、不出现“部分盘释放、部分盘保留”。
  - 并发调用 `AkRemoveDisk` 与 `AkClose`，确认拆卸锁让 sweep 等在拆的盘收尾，不会释放另一个线程正在重试的 `AK_DISK`。
  - 注入 `REMOVE_ALL` 的 BUSY/超时，确认 `AkClose`/`AkSessionRemoveAllDisks` 会重试，而不是把失败当成功。
- **KMDF 清扫状态**：
  - 让 SCSI 的 `RemoveAllDisks` 返回 `STATUS_DEVICE_BUSY`，确认 `ControlSendSessionCleanupBounded` 从 `SRB_IO_CONTROL.ReturnCode` 读到 BUSY 并触发关闭 owner 重试；不能只看 `IoStatus.Status`。
- **BackendRust 单一拆除**：
  - 并发 `remove_managed_disk` 和 `close`；确认只有一个调用者置位 `removing`，第二个等待后按当前 handle 判断，不重复调用 `AkRemoveDisk`。
  - 并发 `try_create_managed_disk` 同一 target；确认失败方不会删除成功方插入的 runtime。
  - 建盘过程中查询快照，确认显示 `creating`；此时删除返回 `disk-creating`。
  - `AkRemoveDisk` 返回后确认 handle 清零、media 释放、runtime 删除；没有 `closing=true` 特殊分支。
  - 进程退出时确认所有未完成拆除的盘按 Discard 处理，不等待网络；`BackendContext::Drop` 不调用受控 `close()`，worker 卡住时进程仍能结束。
  - 受控关闭时确认 `AkClose` 全有或全无：部分 worker 停不下来就不返回，不出现部分盘释放、部分盘保留。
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
  - CLI 的 `cc scan=20 ttl=20` 解析后保存 100ms，显示值与生效值一致。
  - 检查默认值表只在 `cache/cache-SDK文档.md`，`runtime-constraints.md` 只引用不复制。
- **回归**：
  - debug 和 release 各跑一轮关闭/挂载/拔出的长稳；debug 不触发 `YDCF` / `YDCS`，release 不出现关闭硬挂。
  - 保留归档 TODO 中尚未执行的 release 硬挂确认和 200 轮长稳，不在本轮重复定义。

## 定夺落地（2026-12-05）

- **gateway 按序透明转发**：新增 per-session “已准入、未进入 gateway→storer writer” 计数和 enqueue observer；`SessionPause` 等该计数归零后以 normal 帧发出，排在预暂停 data 之后。超时在 5 秒控制预算内返回 `0x1201` 并复位客户端 writer gate。`SessionResume` / `CompactRenegotiate` 仍走 urgent。
- **storer renegotiate**：安装新版本前等待该 session 的 `dataPending` 归零（请求解码 + 响应入队），不设超时；暂停 session 的 normal 队列满改为阻塞而非断连。不再需要读时版本或 wire 标签。
- **urgent 优先级**：删除 8 帧让步，urgent 非空即优先；客户端本来就严格优先。
- **media 所有权**：BackendRust 的 media 实例和直写目标等待改为无限等待；拆除期间保持 `removing`，完成 `AkRemoveDisk` 后置 `removed` 并在 release 完成后才复位。
- **typed outcome**：`remove_managed_disk_with_media` / `cold_eject_managed_disk_with_media` 返回 `Result<Option<Box<dyn Media>>, RemoveError>`；`Ok(None)` 表示已不存在/已移除/介质已被接管。
- **同步**：host-media 先 flush cache，再直写 staging，staging 不进 cache；失败保持 `Syncing`，用户停止才 Discard。
- **预算诊断**：YDDR 新增 `register_budget_probe`，sampler 只在诊断 session 活动时检查；AppKernel 增加 `AkQueryDiskWaitState`（WaitStage/Generation/回调/worker 计数），BackendRust 注册 `appkernel-disk-wait` probe，超预算触发 `BUDGET_EXCEEDED` incident。
- **C5**：客户端 TLS 握手和 Hello 共用一个 5 秒 bootstrap deadline，`transport.md` 同步。

仍保留的选择：

- `AkRemoveDisk` 的 TIMEOUT/`UNSUCCESSFUL` 无限重试和 release 的“不返回”按 C 接受；诊断已通过 AppKernel WaitStage + YDDR budget probe 暴露，但没有自动恢复出口。
- release 的调用模型（哪个线程、UI 显示什么、看门狗如何暴露）仍需在宿主层写清。
- yddr 四个快照条目不在本 TODO 范围内，仍需单独承载。

## 开发原则

1. **极简核心原则**：不新增全局作业槽、不新增第二套生命周期状态机；SCSI 只保留 per-target 栅栏，BackendRust 只保留一个拆除 owner。删除 `Abandoned`、`discard_all_disk_runtime_state` 的保留分支和 `ok || closing`，不靠上层再加一层判断。
2. **激进更新原则**：直接删除 `AkRemoveDisk` 的 TIMEOUT 保留态、`AkClose` 的部分释放、`closing=true` 特殊分支、`WaitSessionIdle`、`0x1205` 的排空含义和重复的缓存默认值表；不为旧行为保留兼容分支。
3. **单一来源原则**：target 生命周期只在 SCSI 的 per-target 栅栏；`AK_DISK` 只在 AppKernel 释放；media/runtime 只在 BackendRust 释放；关闭只有一个 owner；暂停只保留“读循环准入”和“writer 输出”两个职责点。
4. **边界检查原则**：SCSI 在命令入口检查栅栏和参数；暂停在读循环入口判断准入；BackendRust 在 runtime 锁内原子取 handle；退出确认在退出入口统一统计。
5. **结构重构与层次依赖原则**：改动留在现有 `session`、`control`、`write/slot`、`cleanup`、`runtime` 组件内，不新增中转层；协议规则归 `protocols/network`，实现策略归 `projects/server` 和 `projects/tauri-client`。
6. **删除优先原则**：删除 `Abandoned`、`AkDiskIsAbandoned`、`AkDiskTeardown` 的 FALSE 返回、`discard_all_disk_runtime_state` 的 handle 判断、`remove_all` 的 `ok || closing`、`drain_for_release` 的会话不可用 fallback。每增加一个判断，先确认不能用删除旧分支解决。
7. **测试覆盖原则**：本轮修改涉及并发、超时、故障恢复和协议时序，测试必须覆盖栅栏被占、REMOVE_DISK 超时、worker 停不下来、并发 remove/close、AkClose 部分残留、写回调停机、安全删除与关闭交错、暂停前后帧和跨重协商。只跑 happy path 不算完成。
8. **文档跟随实现原则**：`AppKernel-SDK文档.md` 的 `AkRemoveDisk` / `AkClose` 后置条件、`close-invariants.md`、协议文档、项目文档和缓存文档与代码同一次提交更新；不保留“失败保留”“部分释放”“旧排空语义”的过渡说法。
9. **语言风格原则**：文档和注释沿用现有术语（per-target 栅栏、准入、扣住、清扫、冷拔）；每条写清执行者、动作和可观察结果，不用比喻词替代具体流程。协议边只写方向和时序，不写队列实现。
