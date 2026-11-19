# STOP 握手与 staging 接管（收窄版）

状态：待实现。替代已删除的 `todo-network-sync-state.md` 与 `todo-removal-policy-safe-eject.md`。
执行同时遵循：

- [`docs/development/development-principles.md`](../development/development-principles.md)
- [`docs/development/workflow.md`](../development/workflow.md)
- [`docs/development/runtime-structure.md`](../development/runtime-structure.md)
- [`docs/progress/README.md`](../progress/README.md)

## 1. 目标

1. **STOP 进入弹出**：`START STOP UNIT(LoEj=1)` 到达后置 `EjectPending`，之后新写 SRB 一律
   以 `SRB_STATUS_ERROR` + sense `ABORTED COMMAND` 拒绝（不用 `BUSY`，避免重试落在设备摘除后）。
2. **先排水位**：驱动压住 STOP 不通知应用，等该 target 在途写排空，**上限 5 s**；超时直接
   按弹出失败完成，不进入接管阶段。
3. **排水位后通知应用**：交付 `StopPending` 事件（原 `AdoptRequest`，编号不变）。
4. **应用接管 staging**：把“已 ack、未提交”的记录移入 media 独立缓冲，**3 s 内**回
   `AdoptStagingAck`；成功完成 SRB，失败/超时 SRB 报错、设备保留。
5. **失败复位**：拒绝 STOP 后清 `EjectPending` 与 latch，恢复接受写；下一次弹出可重走。
6. **ack 丢失 = 该盘不可继续用**：应用侧 ack 发送失败或超时，不能静默继续——该盘进入
   “同步中/不可写”，由用户显式处理（避免独立缓冲与后续写对同一 offset 乱序）。
7. **标准对齐（可选但推荐）**：读 CDB 的 `NO_FLUSH(bit2)` 与 `IMMED(bit0)`；
   `NO_FLUSH=1` 跳过排水位，`IMMED=1` 立刻完成。
8. **保留**：media 停泊、`Syncing`、停止按钮、退出确认、同步中删除拒绝；PnP/unit 移除
   路径维持 best-effort 接管。

## 2. 现状

- 驱动已有 `EjectPending`、event-id 水位、`DiskQueueEjectSrb`、`AdoptStagingAck` 与 3 s
  ack 等待；排水位超时仍是 30 s，写入口拒绝的状态码待定。
- 应用已有 `adopt_managed_disk_staging`（3 s）与 `AdoptQueue`（host-media），
  `Syncing = cache_busy() || adopted_count() > 0`。
- 事实：系统弹出路径上接管几乎总是 0（排水位被 staging 名额卡住），接管是安全网；
  PnP 意外移除才是它能真正捞到数据的路径。

## 3. 工作内容（按顺序）

1. **驱动写入口**：`EjectPending` 时返回 `SRB_STATUS_ERROR`，sense 填 `ABORTED COMMAND`；
   确认不会让文件系统把卷标脏。
2. **排水位超时**：30 s → **5 s**；超时完成 SRB error，复位 `EjectPending`，不动事件 latch
   （还没通知应用）。
3. **STOP 成功后交付 `StopPending`**：排水位完成才投递；等 ack 3 s；ack 失败/超时完成
   SRB error 并复位 `EjectPending`/latch。
4. **协议改名**：`YumeDiskDiskEventAdoptRequest` → `YumeDiskDiskEventStopPending`（保持 = 2），
   同步 AppKernel/BackendRust/客户端/rust-cli 的事件名与注释。
5. **应用 ack 失败处理**：`report_managed_disk_staging_adopted` 失败或超时 → 该盘置为
   `Syncing` 且禁止新写/挂载，记录诊断日志；不要静默回到正常态。
6. **CDB 位解析**：`NO_FLUSH=1` 跳过排水位直接完成；`IMMED=1` 校验后立刻完成。
7. **文档**：`io-lifecycle.md` 更新时序、状态码、失败语义与最坏耗时；progress 记录实现与验证。

## 4. 实现细节

- **排水位判据**：`PendingWriteCount` 里 `EventId <= WatermarkEventId` 的写全部被应用 ack。
  只等应用接手，不等 cache、不等远端。
- **预算**：排水位 5 s + 接管 3 s，最坏 8 s；classpnp 会对失败的 STOP 重试，用户感知最坏
  可能是 3 倍，文档写明。
- **失败语义**：排水位超时 → 弹出失败、设备保留、应用状态不变；接管失败 → 同上。
- **接管成功但 ack 丢失**：应用已经把记录移出 staging，驱动却按失败处理，设备仍挂着；
  应用必须把该盘视为不可用（第 5 条），否则独立缓冲与后续写会乱序。
- **事件顺序**：`StopPending` 先于 `TargetRemoved`（PnP 路径）；latch 仍然按 kind 分别记录，
  不会互相覆盖。
- **不改的部分**：`Syncing` 的判据（`cache_busy() || adopted_count() > 0`）、卡片“缓存中”
  只看 cache、冷拔保持 alpha6.1。

## 5. 测试

- 单元：
  - `EjectPending` 时写入口返回 `ABORTED COMMAND`；
  - 排水位超时（5 s）完成 SRB error 并复位；
  - ack 超时/失败完成 SRB error 且 latch 可重投；
  - 应用 ack 失败 → 盘置为不可用；
  - `NO_FLUSH=1` 跳过排水位、`IMMED=1` 立刻完成（CDB 位表驱动）。
- VM：
  - 干净弹出：排水位立即完成 → `StopPending` → 接管（预期 0 条）→ 设备移除；
  - 用 yddr `hold` 堵住媒体写 → 排水位 5 s 超时 → 弹出失败、设备保留、可继续读写；
  - 接管失败注入（临时让 `adopt_pending` 返回错误）→ 弹出失败、staging 不丢；
  - ack 丢失注入 → 该盘进入同步中/不可写。
- 构建回归：SCSI/KMDF 0 警告、`cargo test`（host-media / rust-cli / tauri-client）、`pnpm build`。

## 6. 开发原则

- **极简核心**：只改预算、状态码、事件名与失败处理，不新增线程模型/协议字段。
- **单一来源**：未提交数据只由 media 持有（cache + adopted）；驱动只认
  `AdoptStagingAck`；UI 只读状态。
- **边界检查**：5 s 排水位、3 s ack、ack 失败即拒绝、ack 丢失即不可用。
- **删除优先**：删除已完成的两个旧 TODO；不保留“立刻完成 STOP”的旧路径。
- **文档跟随实现**：完成项写 `docs/progress/`，本文件只保留未完成项。
