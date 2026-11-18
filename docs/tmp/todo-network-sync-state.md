# 网络盘“同步中”状态与拔出语义 TODO（收尾验证）

状态：当前轮，实现已完成，剩 VM 端到端验证。

执行同时遵循：

- [`docs/development/development-principles.md`](../development/development-principles.md)
- [`docs/development/workflow.md`](../development/workflow.md)
- [`docs/development/runtime-structure.md`](../development/runtime-structure.md)
- [`docs/progress/README.md`](../progress/README.md)

## 1. 目标要求

实现结果（已落地的语义，作为验证口径）：

1. 客户端“拔出”= 冷拔：直接停 target，不等待系统 flush，也不等待 cache 同步；
   cache 繁忙时保留确认框，确认后丢弃应用侧未提交数据。
2. 安全删除只走系统入口；系统弹出后网络盘把介质停泊在 runtime 上，进入“同步中”。
3. “同步中”为网络盘专属状态：主按钮为“停止”，挂载/编辑/删除/cache 开关不可用。
4. 同步自然完成（脏数据归零）后自动销毁介质回未挂载；“停止”丢弃残余数据回未挂载，
   网络会话不动。
5. 断网只暂停同步，不改变磁盘状态；恢复后继续。

本待办剩下的验收（部分已做，见 `docs/progress/2026-11-18.md`）：

| 项 | 判据 |
| --- | --- |
| 慢链路系统弹出 | 写 1 GiB 后资源管理器“弹出”：设备消失，卡片进入“同步中”，完成后回未挂载；重挂载后哈希一致 |
| 同步中断网 | 状态保持“同步中”并显示连接中，不断开磁盘；网络恢复后继续提交直至完成 |
| 停止 | 同步中点“停止”：立即回未挂载，可重新挂载并正常读写；其它磁盘不受影响 |
| 冷拔 | cache 忙时弹确认；确认后立即停 target，不等待远端；重挂载正常 |
| 互斥 | 同步中挂载/编辑/删除不可用；直接调用命令返回 `disk-syncing` |

## 2. 当前现状

- 实现已完成并通过单元测试、驱动与前端构建；未在 VM 上跑端到端。
- 已知既有失败：`backend::network_media::tests::read_locked_splits_large_requests_by_raw_limit_on_bypass_path`，
  与本轮改动无关，单独运行也失败。
- 驱动侧本轮顺带删除了临时探针（`AKPROBE`、`YUMEDISK_DEBUG_STATE`/`PATH_PROBE`、
  miniport Debug* 计数器）；YDDR 框架未动。

## 3. 工作内容

按执行顺序排列，首项为当前优先动作。

1. **修冷拔卡死**：storer 已死、AppKernel 写线程阻塞在网络调用上时，冷拔命令会停在
   `AkDiskStopWorkers` 等待 worker 退出，UI 一并挂起。让冷拔先解除介质的会话绑定
   （或给 worker 停止加超时），保证“停 target”不被网络阻塞拖住。
2. **覆盖大块直写的待提交数据**：1 MiB 对齐写绕过 cache 进会话发送队列，
   `cache_busy()` 看不到；远端不可用时它们堆在 staging，不会进入“同步中”。
   要么把会话发送队列的待提交量纳入判定，要么让这类写在网络不可用时退回 cache。
3. **“同步中”界面验证**：用可复现的慢链路（或让 cache 真正累积脏块）复现
   “系统弹出 → 同步中 → 完成/停止”，确认按钮、徽标与禁用规则。
4. **停止与断网**：同步中切断网络确认状态不变；恢复后继续提交；点“停止”立即回未挂载。
5. **归档**：把验证结果写入 `docs/progress/`，本文件只保留未完成项。

## 4. 实现细节

- 停泊的介质放在 `DiskRuntime.media`，与内存盘用法一致；`Syncing` 期间只有
  “完成 / 停止 / 删除确认丢弃”能取走它。
- 完成判定只看 `media.cache_busy()`（cache 脏块归零），由现有 100 ms runtime watcher
  采样，不新增线程。
- 停止复用 `Cache::drop` 的停止路径；`discard_pending()` 只置标记，`Drop` 里关闭
  本地会话绑定唤醒等待网络的 worker。
- 网络会话（`NetworkClientState` 里的逻辑会话）在停止、拔出、同步中都保持不动。

## 5. 测试工作

- 已通过：4 项单元测试；客户端 121 项中 120 通过；SCSI/KMDF 0 警告；
  `pnpm build` 通过；VM 上冷拔（含阻塞场景）与会话断开保持状态已确认。
- 待做：上一节 1–4。
- 观察点：同步中切网络后的会话状态、停止后 worker 是否及时退出、冷拔后
  重挂载是否复用同一 target。

## 6. 开发原则

本轮逐条遵循 [`docs/development/development-principles.md`](../development/development-principles.md)，
每条只写本轮的具体约束：

- **1. 极简核心**：不新增线程/协议；完成判定复用 watcher 与 `cache_busy()`。
- **2. 激进更新**：CM 拔出代码与 5 s 超时已直接删除，不保留开关。
- **3. 单一来源**：未提交数据只看 `media.cache_busy()`；状态只由 runtime 持有。
- **4. 边界检查**：`Syncing` 下的挂载/编辑/删除在命令层拒绝，不只靠 UI。
- **5. 结构重构与层次依赖**：状态在 `state/disk_runtime.rs`，事件处理在
  `workflow/backend_runtime`，完成判定在 `workflow/runtime_disk.rs`，UI 只做映射。
- **6. 删除优先**：`eject.rs`、超时辅助、`disk-in-use` 分支已删除。
- **7. 测试覆盖**：已覆盖停泊、收尾、停止、拒绝；端到端待补。
- **8. 文档跟随实现**：完成项已写入 `docs/progress/2026-11-18.md`；io-lifecycle.md
  的语义同步仍待办。
- **9. 语言风格**：沿用 `target`、`media`、`cache`、`sync`、`pending` 等术语。

本轮附加约束（不属于仓库开发原则）：冷拔语义明确为“物理拔盘”，应用不承诺系统缓存
落盘；同步中允许与会话重连共存，断网只暂停不丢数据；停止由用户承担数据丢失。
