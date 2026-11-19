# 网络盘安全弹出与“同步中”完整计划

状态：已收尾。策略页/拒绝行为、接管握手、驱动弹出时序、应用接入、INF 打包与
安装/卸载都已完成并验证；唯一保留项是“非空 staging 接管”，它在当前 ack/提交时序下
不可达，作为安全网保留（`docs/progress/2026-11-19.md`）。
执行同时遵循：

- [`docs/development/development-principles.md`](../development/development-principles.md)
- [`docs/development/workflow.md`](../development/workflow.md)
- [`docs/development/runtime-structure.md`](../development/runtime-structure.md)
- [`docs/progress/README.md`](../progress/README.md)

## 1. 目标要求

1. **策略页**：每个 target 出现「策略」页；设备写缓存锁死（`WCE=0`，`MODE SELECT`
   拒绝打开）；默认“快速删除”并在重启后保持。
2. **冷拔（保持 alpha6.1）**：停 target → 丢 cache/media → 回未挂载。不取消在途请求、
   不关会话、不动共享连接。cache 忙时保留确认框，确认即丢系统缓存与应用缓存。
3. **系统弹出感知**：驱动在 `START STOP UNIT`(LoEj) / `HwUnitControl` 移除 / unit PnP
   移除三处完成事件槽；应用靠事件把状态转回未挂载，不轮询。
4. **staging 接管**：系统弹出时，把该 target 中“已 ack 但还没 commit 进 media”的
   staging 记录整体 move 进 media 的独立缓冲；接管成功后驱动才完成弹出命令，
   接管失败则弹出失败，宁可拒绝也不丢数据。
5. **同步中**：网络盘专属状态。系统弹出后 media 停泊在 runtime 上继续提交；
   `cache_busy()` 与独立缓冲计数**都**为假才算排空，自动回未挂载；主按钮变“停止”，
   期间禁止挂载/编辑/删除/cache 开关。
6. **停止**：丢弃 cache 与独立缓冲，回未挂载；会话与连接不动。
7. **退出与删除**：同步中退出弹确认框；同步中删除直接拒绝，先停止。
8. **不做**：改协议语义、staging→runtime 迁移、取消/中止机制、轮询、为“弹出必须成功”
   挂起应用侧处理。

验收：

| 项 | 判据 |
| --- | --- |
| 策略页 | 「策略」页可选“快速删除/更好的性能”；写缓存勾选框不可选；重启后设置保持 |
| 拒绝行为 | 卷上有打开文件时，两种策略、两个系统入口都拒绝：设备保留、应用状态不变 |
| 快速删除 | 无占用时系统弹出成功；应用进“同步中”或直接未挂载，不出现长时间等待 |
| 更好的性能 | 无占用时系统弹出成功，记录 flush 耗时；有占用时拒绝 |
| staging 接管 | cache 阻塞时系统弹出：staging 全部进独立缓冲，设备移除后应用进“同步中” |
| 接管失败 | 3 s 内接管不成：弹出失败，设备保留，staging 不丢 |
| 同步结束 | `cache_busy() == false` 且 `adopted_count() == 0` 后自动回未挂载；重挂载哈希一致 |
| 断网 | 同步中断网只暂停、状态不变；恢复后继续 |
| 停止 | 立即回未挂载，会话在线，可重挂载 |
| 冷拔 | 确认后立即停 target，不等远端 |

## 2. 当前现状

- **已落地**：事件槽（`START STOP UNIT` LoEj、`HwUnitControl`、unit PnP）、
  `TargetRemoved` 派发、`DiskRuntimeStatus::Syncing` 与自动收尾、`stop_disk_sync`、
  同步中的命令层互斥、`event_reconciler`/`cleanup` 跳过同步中、退出确认框、
  `YumeDiskDisk.inf`（`RemovalPolicy=3`）。
- **已验证**：快速链路下系统弹出事件触发并正确更新状态；冷拔在阻塞场景不冻结 UI；
  会话断开时已挂载盘保持状态；策略页/默认快速删除/写缓存锁死/占用拒绝/无占用弹出
  （见 `docs/progress/2026-11-19.md`）。
- **未解决**：系统弹出时 staging 里的待提交记录挂在 BackendRust 的 target runtime 上，
  `AkRemoveDisk` 会连带丢弃；`apply_target_removed` 只看 `media.cache_busy()`，
  因此这类数据不会进入“同步中”。
- 已知既有失败：`backend::network_media::tests::read_locked_splits_large_requests_by_raw_limit_on_bypass_path`
  （与本轮无关）。
- 验证环境：`tools/yumedisk_fault_proxy.py` 可按 opcode 延迟/丢弃帧；`tc` 对 vmnet8
  VM 间流量不生效，逐帧 sleep 会造成心跳队头阻塞。

## 3. 工作内容

按执行顺序排列，首项为当前优先动作。

1. ~~**策略页与拒绝行为验证（不改代码）**~~ 已完成，结果见
   [`docs/progress/2026-11-19.md`](../progress/2026-11-19.md)：策略页（管理员可见）、
   默认快速删除、写缓存锁死、占用时拒绝、无占用时弹出均符合验收；`YumeDiskDisk.inf`
   已在 VM 上以 `oem48.inf` 安装到全部实例，新实例自动写入 `RemovalPolicy=3`。
2. **接管 ABI**
   - `shared/yumedisk_proto.h`：新增 `YumeDiskCommandAdoptStagingAck = 34`，
     载荷 `{ TargetId, Status, AdoptedCount, RemainingCount }`（应用 → 驱动）；
   - AppKernel：`AkProtocolAdoptStagingAck(...)` 发送该命令；
   - miniport control：处理该命令，唤醒等待中的弹出 SRB。
3. **BackendRust 接管入口**
   - `BackendContext::adopt_managed_disk_staging(target_id, timeout) -> AdoptOutcome`：
     在 runtime 写锁内按 event id 顺序 `take_record_locked`，fragment 的 `(offset, Vec<u8>)`
     move 给 media；有界 `try_write`（上限 3 s）；
   - 返回 `{accepted, remaining, status}`；失败不改 staging（记录仍在，target 被拒绝移除）。
4. **Media 独立缓冲**
   - `Media` 增加 `fn adopt_pending(&self, writes: Vec<(u64, Vec<u8>)>) -> Result<(), BackendError>`；
     默认实现按顺序 `write_locked`（文件/内存盘，本地毫秒级）；
   - `NetworkMedia` 覆盖：入 `AdoptedQueue`（`Mutex<VecDeque>` + `Condvar` + stop），
     由每个网络盘一个常驻 worker 逐条 `write_locked`；失败放回队首，等会话恢复重试；
   - **双轨保留**：`cache_busy()` 仍然只表示 cache 自己的脏块；独立缓冲另给
     `Media::adopted_count()`（默认 0）。两者不合并，"同步中"由 runtime 判定为
     `cache_busy() || adopted_count() > 0`，都为假才算排空；
   - 结构改为 `Arc<NetworkMediaInner>` + `Weak` 给 worker；`Media` 实现转发。
5. **驱动侧弹出时序**
   - `START STOP UNIT`(LoEj) 不再立即完成：先完成事件槽，再把 SRB 排进 flush worker；
   - worker：等 `PendingWriteCount==0`（有界）→ 触发应用接管 → 等 `AdoptStagingAck`
     （上限 3 s）→ 成功完成 SRB，失败/超时以错误完成；
   - `HwUnitControl` / unit PnP 移除没有可拒绝的返回：尽力接管，失败记诊断后继续移除。
6. **应用侧接入**
   - `apply_target_removed`：收到事件后先 `adopt`，再 `remove_managed_disk_with_media`，
     然后按 `cache_busy() || adopted_count() > 0` 决定停泊/未挂载；接管失败按现行为
     收尾并记诊断；
   - 发送 `AdoptStagingAck` 给驱动；
   - 同步中/停止/退出/互斥逻辑保持现状；“同步中”判定改为
     `cache_busy() || adopted_count() > 0`，停止/冷拔同时清 cache 与独立缓冲。
7. **文档与归档**
   - 结果写 `docs/progress/`；`docs/protocols/driver-app/io-lifecycle.md` 同步
     “弹出 = 系统 flush 边界 + 接管边界”。

## 4. 实现细节

- **接管只做所有权转移**：不碰 cache、不写远端；staging 记录与 slot buffer 的所有权
  一次性 move，微秒级。
- **顺序**：按 event id 升序取（`BTreeMap` 迭代序），与 commit 线程的响应顺序一致，
  同一 offset 不颠倒；取记录与 commit 线程互斥，不会重复提交。
- **flush 与接管的先后**：先等 `PendingWriteCount==0`（系统已把脏块交给应用），
  再接管 staging；这样接管的是“系统 flush 之后仍未 commit 的残余”，语义最干净。
- **失败语义**：3 s 内未完成接管/未收到 ack → SRB 以错误完成 → 系统弹出失败，
  设备保留；staging 不动；应用不改变状态。
- **接管后的数据流**：`AdoptedQueue` 跟着 media 走；`同步中` 期间 worker 继续写；
  停止/冷拔/退出清空队列并停 worker（退出有界，一个 `ensure_currently_usable` 周期）。
- **本地盘**：默认 `adopt_pending` 直接 `write_locked`（文件 fsync/内存拷贝，毫秒级），
  失败则拒绝弹出。
- **Direct 网络盘**：同样入队，worker 直连远端慢慢写；“同步中”判定包含
  `adopted_count()`，所以 Direct 盘也能进“同步中”。
- **双轨判定**：cache 的忙状态与独立缓冲的计数各自独立，由 runtime/ watcher 组合出
  “同步中”（`cache_busy() || adopted_count() > 0`）；media 内部不提供合并后的“忙”。
- **“缓存中”徽标不并入接纳区**：卡片徽标维持现状（`cache_busy()` 与现有的 staging
  未完成计数），**不要**把 `adopted_count()` 加进去。接纳区只影响“同步中”状态与
  排空判定；否则用户会在“同步中”之外又看到一个含义不同的“缓存中”。
- **不新增状态**：对用户只区分“已挂载 / 同步中 / 未挂载”；诊断里分项显示
  cache 脏块数与独立缓冲条数。

## 5. 测试工作

- 单元测试：
  - adopt 顺序与去重、move 后 staging 为空；
  - `AdoptedQueue` 排干后 `adopted_count() == 0`（`cache_busy()` 不受影响）；
    停止清队列并停 worker；
  - 失败重试不丢条目、重试计数增长；
  - 本地 media 的默认 `adopt_pending` 成功/失败路径；
  - `apply_target_removed`：接管成功 → 同步中；接管失败 → 按现行为并记诊断。
- 协议/驱动：`AdoptStagingAck` 的匹配与超时完成（VM 上验证）。
- VM 端到端：
  - 策略矩阵（见验收表）；
  - 阻塞 cache（fault proxy 丢弃 `write-at` 响应）→ 系统弹出 → 同步中 → 恢复后自动完成；
  - 同步中断网/恢复、停止、退出确认、同步中挂载/删除被拒；
  - 冷拔、内存/文件盘弹出回归；
  - 写 1 GiB 后经各路径拔出，重挂载哈希比对。
- 构建回归：SCSI/KMDF 0 警告、客户端 `cargo test`、`pnpm build`。

## 6. 开发原则

本轮逐条遵循 [`docs/development/development-principles.md`](../development/development-principles.md)，
每条只写本轮的具体约束：

- **1. 极简核心**：接管只新增一条命令和 media 的一个队列，不新增线程模型（每盘一个
  worker，随 media 生命周期），不改协议语义。
- **2. 激进更新**：不保留“事件后抢锁接管”的旧路径（接管只有命令路径一个入口）；
  abort/取消实验已删除，不再回补。**但 cache 忙与独立缓冲计数必须保持双轨**：
  两者来源不同，只在“同步中”判定处组合，不在 media 内部合并成一个忙状态。
- **3. 单一来源**：未提交数据只由 media 持有（cache + adopted）；驱动只认
  `AdoptStagingAck`；UI 只读状态。
- **4. 边界检查**：接管有 3 s 上限；失败即拒绝弹出；`AdoptStagingAck` 必须匹配
  target 与在等 SRB，不匹配直接丢弃。
- **5. 结构重构与层次依赖**：协议在 `shared/`，命令处理在 miniport `control/`，
  接管在 `BackendRust/runtime`，队列在 `NetworkMedia`，事件编排在
  `workflow/backend_runtime`；不把 cache 细节渗进驱动。
- **6. 删除优先**：不为兼容保留旧“事件后抢锁”路径；接管只有命令路径一个入口。
- **7. 测试覆盖**：上面列出的单测 + VM 矩阵；失败路径（接管超时、ack 超时、
  写失败退回）都要有覆盖。
- **8. 文档跟随实现**：完成项写 `docs/progress/`，本文件只保留未完成项；
  io-lifecycle.md 随实现更新。
- **9. 语言风格**：沿用 `target`、`media`、`staging`、`adopt`、`sync`、`pending`；
  按 `docs/rules/documentation-rules.md` 检查新增段落。

本轮附加约束（不属于仓库开发原则）：冷拔保持 alpha6.1；同步中允许与会话重连共存；
停止由用户承担数据丢失；接管失败优先于丢数据。
