# 网络盘“同步中”状态与拔出语义 TODO

状态：当前轮，未开始。

执行同时遵循：

- [`docs/development/development-principles.md`](../development/development-principles.md)
- [`docs/development/workflow.md`](../development/workflow.md)
- [`docs/development/runtime-structure.md`](../development/runtime-structure.md)
- [`docs/progress/README.md`](../progress/README.md)

## 1. 目标要求

1. 客户端的“拔出”按钮语义等于**物理拔盘**：直接停用 target，不走
   `CM_Request_Device_Eject`，不等待系统 flush，不做占用检查。cache 繁忙时保留现有
   确认框；用户确认后**不等 cache 同步**，直接销毁 cache 与 media。用户同时承担
   系统缓存和应用缓存都没写到远端的后果。
2. 安全删除只走系统入口（资源管理器“弹出”、任务栏、`IOCTL_STORAGE_EJECT_MEDIA`）：
   系统把脏块交给应用、应用 ack 后设备消失，应用由事件槽感知并自动更新状态。
3. 系统弹出后，**网络盘**把 media 停泊在 runtime 上：目标已释放，但 cache、队列和
   会话句柄继续存在，后台继续向远端提交。
4. 新增磁盘状态“同步中”（网络盘专属）：目标已释放、cache 仍有未提交数据。
   此状态下主按钮变为“停止”，挂载、编辑、删除、cache 开关全部不可用。
5. “停止”语义：停止当前 cache/队列残余同步任务，丢弃未提交数据，清掉 media，
   回到“未挂载”；**网络会话不动**。停止不等远端，也不要求任务有结果。
6. 同步自然完成（脏数据归零）后自动销毁 cache/media，回到“未挂载”，所有操作解锁。
7. 会话断开只让同步暂停，不改变磁盘状态；网络恢复后继续提交。
8. 删除客户端里所有 `CM_*` 拔出代码、调用超时和强制停用分支。

验收：

| 项 | 判据 |
| --- | --- |
| 冷拔 | cache 忙时弹确认；确认后立即停 target，不等待远端提交 |
| 系统弹出 | 资源管理器“弹出”后设备消失，网络盘进入“同步中”，其它盘直接回未挂载 |
| 同步完成 | 脏数据归零后自动回未挂载，cache 销毁，可重新挂载并读出正确数据 |
| 同步中断网 | 状态保持“同步中”，会话显示连接中；网络恢复后继续提交直至完成 |
| 停止 | 点击后立即回未挂载，media/cache 被丢弃，会话与其它盘不受影响 |
| 同步中禁用 | 挂载/编辑/删除/cache 开关在“同步中”均不可用，后端也拒绝 |
| 内存/文件盘 | 拔出路径与现在一致：直接回未挂载，没有“同步中” |

## 2. 当前现状

**拔出路径**

- `windows/tauri-client/src-tauri/src/backend/disk_service/eject.rs` 用 SetupDi +
  `CM_Request_Device_Eject` 做“安全删除”，`mount.rs` 外面套了 5 s 超时并在超时后
  强制 `AkRemoveDisk`；这两处与第 1 条目标冲突，全部删除。
- `mount.rs::eject_local_disk` 与 `network/runtime_flow/mod.rs::eject_network_disk`
  都是“释放 target → 收拾 runtime”；网络盘额外 `drop(media)`。
- `media.rs` 的 `Media` trait 只有 `cache_busy()`，没有“放弃未提交数据”的入口。

**media 生命周期**

- `NetworkMedia` 的 `cache`（含 temp 目录）和 `DiskSession` 句柄都挂在 media 上，
  `Drop` 里会同步 `flush_and_wait(CACHE_QUIESCE_TIMEOUT)`；flush 失败就关会话并丢弃
  cache。也就是说现在拔出网络盘会阻塞等远端，等不到就丢数据。
- 内存盘拔出时已经用 `restore_media` 把 media 挂回 runtime，文件盘直接 `drop`。

**状态与 UI**

- `DiskRuntimeStatus` 只有 `Unmounted` / `Mounted` / `Invalid`；
  `DiskCard.vue` 的主按钮只区分“挂载/拔出”，编辑和删除始终可用。
- `cache_busy` 徽标来自 `is_write_busy`，等于 `has_unflushed_writes`（本仓库的
  busy 判定语义修正见 [`todo-cache-busy-stuck.md`](todo-cache-busy-stuck.md)）。
- `event_reconciler::reconcile_missing_or_dead_sessions` 会把所有非 Invalid 的网络盘
  按“必须有可用会话”处理并置为无效；同步中的盘不能被它清掉。

**已有能力**

- 驱动在 `START STOP UNIT`(LoEj) / `HwUnitControl` 移除 / unit 级 PnP 移除时完成
  `YUMEDISK_DISK_EVENT` 事件槽；客户端 `apply_target_removed` 已经能收到并处理。
- cache 的 `activity_snapshot()` 已提供 `dirty_block_count`（resident + temp_live +
  pre_write），可以直接作为“是否还有未提交数据”的判据。
- runtime watcher（100 ms）已经在采样并推送磁盘列表变化。

## 3. 工作内容

按执行顺序排列，首项为当前优先动作。

1. **删除 CM 拔出路径**
   - 删除 `disk_service/eject.rs`、`mod eject`、`is_target_present` 相关残留、
     `mount.rs` 里的 `EJECT_SYSTEM_TIMEOUT` / `run_with_timeout` / 强制停用分支 /
     `CONFIGRET` 分支 / `"disk-in-use"` 错误。
   - `eject_local_disk` 退化为“释放 target → 收拾 runtime”。
2. **冷拔不等同步**
   - `Media` trait 增加 `discard_pending()`（默认空实现）；`NetworkMedia` 实现为置
     “丢弃”标记，`Drop` 看到标记就跳过 `flush_and_wait`，直接唤醒 worker、丢弃
     cache、删 temp 目录。
   - 本地盘与网络盘的拔出路径都先 `discard_pending()` 再 `drop(media)`。
3. **系统弹出的停泊**
   - `apply_target_removed`：网络盘且 `media.cache_busy()` 为真 → `restore_media` +
     `set_syncing()`；否则按现状丢弃并回未挂载。内存盘保持 `restore_media`。
   - 同步中期间不得把 media 从 runtime 上拿走（挂载、删除、失效清理都要挡）。
4. **同步中状态**
   - `DiskRuntimeStatus` 增加 `Syncing`，`mounted_target_id()` 返回 `None`；
     `query.rs` / `mapper.rs` / DTO / 前端 `DiskStatus` 同步增加。
   - `event_reconciler::reconcile_missing_or_dead_sessions` 跳过 `Syncing`。
5. **完成判定与自动收尾**
   - 在 runtime watcher 的采样里增加一步：`Syncing` 且 media 的 `cache_busy()` 为假 →
     丢弃 media、状态改 `Unmounted`、计入 `changed` 推送前端。
6. **停止**
   - 新增 Tauri 命令 `stop_disk_sync`（参数 `localDiskId`）：仅对 `Syncing` 生效，
     `discard_pending()` + 丢弃 media + 回未挂载；会话不动。
7. **互斥**
   - `mount_local_disk`、`update_disk`（cache 开关）、删除流程在 `Syncing` 时返回明确
     错误；UI 同时禁用对应按钮。
8. **UI**
   - `DiskCard.vue`：`Syncing` 显示“同步中”徽标，主按钮变“停止”并触发新事件；
     编辑/删除禁用；网络盘“连接中”徽标照常显示，两者可以同时出现。
   - `HomePage.vue` 接上停止动作并刷新列表；`diskClient.ts` 增加 `stopDiskSync`。
9. **文档**
   - 语义写入 `docs/protocols/driver-app/io-lifecycle.md`；完成项写 `docs/progress/`。

## 4. 实现细节

- **冷拔确认**：沿用 `features/ejectDisk/useEjectDiskFlow.ts` 现有流程
  （`disk-cache-busy` → 倒计时确认 → `allowCacheBusy=true`）；后端不再区分是否等待，
  只在最后 `discard_pending()`。
- **停泊的所有权**：media 实例放在 `DiskRuntime.media`，与内存盘现有用法一致；
  `Syncing` 期间 `take_media()` 只能由“停止/完成/删除确认丢弃”调用。
- **完成判定**：只看 `media.cache_busy()`（= cache 脏块归零）。轮询留在现有
  runtime watcher（100 ms）里，不新增线程、不改 cache；如果 watcher 拿不到锁，
  这一拍跳过，下一拍继续。
- **停止的加急**：`discard_pending()` 只置标记；真正停 worker 依赖 `Cache::drop`
  现有的 `stop_requested` 通知与 join。若 worker 卡在网络调用上，按
  `NetworkMedia::drop` 现有做法关闭本地会话绑定把它唤醒，逻辑会话（
  `NetworkClientState`）不参与。
- **会话保持**：同步中不调用任何会话关闭逻辑；`reconcile_missing_or_dead_sessions`
  跳过 `Syncing`，避免断网把盘判成无效并丢掉 pending。
- **重挂载**：同步中禁止；完成后 media 已销毁，按现有流程重新创建 cache 或直连。
- **cache 开关**：仍然是“挂载时决定”；同步中不可改，完成后才解锁。

## 5. 测试工作

- 单元测试：
  - `apply_target_removed`：网络盘 cache 忙 → `Syncing` 且 media 仍在；不忙 → `Unmounted`；
    内存/文件盘行为不变。
  - 自动收尾：`cache_busy=false` 时收尾一次后状态为 `Unmounted` 且 media 为空。
  - 停止：`Syncing` → `Unmounted`，media 被丢弃；非 `Syncing` 返回错误。
  - 互斥：`Syncing` 时 `mount`/`update`/删除被拒绝。
  - `discard_pending` 后 `Drop` 不再执行 `flush_and_wait`（用 test hook 或计数验证）。
- 手工验证（vm_win11 + 慢链路）：
  - 写 1 GiB → 资源管理器“弹出” → 卡片变“同步中” → 完成后回未挂载 → 重挂载比对哈希。
  - 同步中切断网络：状态保持“同步中”+“连接中”；恢复后继续并完成。
  - 同步中点击“停止”：立即回未挂载，重挂载后能正常读写。
  - 冷拔按钮（cache 忙）：确认后立即停 target，不阻塞；重挂载正常。
  - 同步中尝试挂载/编辑/删除：按钮不可用；直接调用命令返回明确错误。
- 回归：内存盘、文件盘的拔出与重挂载；网络盘正常挂载/拔出/删除。

## 6. 开发原则

本轮逐条遵循 [`docs/development/development-principles.md`](../development/development-principles.md)，
每条只写落到本轮的具体约束：

- **1. 极简核心**：不新增线程、不新增协议、不改 cache 内部结构；完成判定复用现有
  watcher 与 `cache_busy()`；停止复用 `Cache::drop` 的现有停止路径。
- **2. 激进更新**：直接删掉 CM 拔出代码和 5 s 超时，不保留开关或兼容分支；
  `eject.rs` 整个删除。
- **3. 单一来源**：是否还有未提交数据只由 `media.cache_busy()` 决定；状态只由
  runtime 持有；UI 不复制判断。
- **4. 边界检查**：`Syncing` 下的挂载/编辑/删除在命令层拒绝，不只靠 UI 禁用；
  停止命令只接受 `Syncing` 状态。
- **5. 结构重构与层次依赖**：状态与 setter 放 `state/disk_runtime.rs`，事件处理放
  `workflow/backend_runtime`，完成判定放 `workflow/runtime_disk.rs` 或 watcher 调用点，
  UI 只做映射与按钮；不把 cache 细节渗到页面组件。
- **6. 删除优先**：删除 `eject.rs`、`run_with_timeout`、`EJECT_SYSTEM_TIMEOUT`、
  `eject-disk-failed`/`disk-in-use` 相关分支和不再使用的导出。
- **7. 测试覆盖**：覆盖停泊、自动收尾、停止、互斥、冷拔丢弃、内存/文件盘回归；
  同步中的断网场景至少手工验证一次。
- **8. 文档跟随实现**：io-lifecycle.md 同步拔出语义；完成后写入 `docs/progress/`，
  本待办不保留已完成项。
- **9. 语言风格**：沿用 `target`、`media`、`cache`、`sync`、`pending` 等术语；
  按 `docs/rules/documentation-rules.md` 检查新增段落。

本轮附加约束（不属于仓库开发原则）：冷拔语义明确为“物理拔盘”，应用不承诺系统缓存
落盘；同步中允许与会话重连共存，断网只暂停不丢数据；停止由用户承担数据丢失。
